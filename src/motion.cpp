// RCVR - motion controllers: game input, hand aiming, two-handed weapons, and
// placing the first-person weapon (gun + arms mesh) on your hand at true scale.
//
// Coordinate spaces
//   tracking : SteamVR seated space converted to Unreal axes (X fwd, Y right, Z up), metres,
//              relative to the recentred head origin (same basis the camera uses).
//   world    : Unreal world. world = bodyEye + yaw(bodyYaw) * tracking * WorldScale.
#include "common.h"
#include "handsign.h"       // the squad hand signals' recogniser
#include "art.h"            // the anti-armour round's size (radius, nose) for the physical reload; the DC-17m's modules' size
#include "counter_data.h"   // where each gun's own ammo display sits on the gun in your hand
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "openvr.h"

// from vr.cpp
vr::IVRSystem*                 VR_System();
const vr::TrackedDevicePose_t* VR_Poses();
void  VR_RecenterBasis(float& yaw0, float pos0[3]);
bool  VR_RecenterValid();
float VR_GameFov();
// from ue2.cpp
bool  UE2_ActorOffsets(int& loc, int& rot);
bool  UE2_FindInputAxes(int& aBaseY, int& aStrafe);
int   UE2_PropOffset(const char* name);
int   UE2_PropOffsetIn(const char* cls, const char* name);
bool  UE2_CallFunction(void* obj, const char* name, void* parms);
bool  UE2_CallNative(void* obj, const char* name, void* parms);   // a numbered native (GotoState, SetPhysics...)
int   UE2_PropOffsetOf(void* obj, const char* name);
void  UE2_LearnClassClass(void* anyObj);
bool  UE2_TargetLocation(void* pc, FVector& out);
bool  UE2_ClassName(void* obj, char* out, int outLen);
bool  UE2_DoMeleeAttack(void* pawn, int yaw);
bool  UE2_TargetLocation(void* pc, FVector& out);
int   UE2_PropOffsetIn(const char* cls, const char* name);
int   UE2_PropOffset(const char* name);
const char* UE2_StateName(void* obj);
void  VR_SetReticle(bool show, const FVector& pos, uint32_t argb, bool ringOnly = false);
void  VR_SetReticle2(bool show, const FVector& pos, uint32_t argb);
void  VR_SetReticleLock(float ring, uint32_t argb);       // the rocket launcher's lock-on ring round the gun's crosshair

static const float kPi = 3.14159265358979f;
static const float kRotToRad = 2.0f * kPi / 65536.0f;
static const float kDeg = kPi / 180.0f;

// ------------------------------------------------------------------ math
struct V3 { float x, y, z; };
static V3    v3(float x, float y, float z) { V3 r = { x, y, z }; return r; }
static V3    add(V3 a, V3 b)    { return v3(a.x + b.x, a.y + b.y, a.z + b.z); }
static V3    sub(V3 a, V3 b)    { return v3(a.x - b.x, a.y - b.y, a.z - b.z); }
static V3    mul(V3 a, float s) { return v3(a.x * s, a.y * s, a.z * s); }
static float dot(V3 a, V3 b)    { return a.x * b.x + a.y * b.y + a.z * b.z; }
static float len(V3 a)          { return sqrtf(dot(a, a)); }
static V3    norm(V3 a)         { float l = len(a); return l > 1e-6f ? mul(a, 1.0f / l) : v3(1, 0, 0); }
static V3    ToUE(float x, float y, float z) { return v3(-z, x, y); }
static V3    RotYaw(V3 v, float a) { float c = cosf(a), s = sinf(a); return v3(v.x * c - v.y * s, v.x * s + v.y * c, v.z); }
// Rotate v about unit axis k by angle a (Rodrigues; sign convention is irrelevant - trims are calibrated live).
static V3 RotAxis(V3 v, V3 k, float a)
{
    float c = cosf(a), s = sinf(a);
    V3 kxv = v3(k.y * v.z - k.z * v.y, k.z * v.x - k.x * v.z, k.x * v.y - k.y * v.x);
    return add(add(mul(v, c), mul(kxv, s)), mul(k, dot(k, v) * (1 - c)));
}
static int32_t ToRot(float rad) { return (int32_t)lrintf(rad / kRotToRad); }
static int32_t Norm16(int32_t r) { return r & 0xFFFF; }

static FRotator RotFromAxes(V3 F, V3 U)
{
    float yaw   = atan2f(F.y, F.x);
    float pitch = atan2f(F.z, sqrtf(F.x * F.x + F.y * F.y));
    V3 R0 = v3(-sinf(yaw), cosf(yaw), 0.0f);
    V3 U0 = v3(-sinf(pitch) * cosf(yaw), -sinf(pitch) * sinf(yaw), cosf(pitch));
    float roll = atan2f(dot(U, R0), dot(U, U0));
    if (g_cfg.invertRoll) roll = -roll;
    FRotator r; r.Pitch = Norm16(ToRot(pitch)); r.Yaw = Norm16(ToRot(yaw)); r.Roll = Norm16(ToRot(roll));
    return r;
}

static void Mul34(const vr::HmdMatrix34_t& a, const vr::HmdMatrix34_t& b, vr::HmdMatrix34_t& o)
{
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 3; ++c)
            o.m[r][c] = a.m[r][0] * b.m[0][c] + a.m[r][1] * b.m[1][c] + a.m[r][2] * b.m[2][c];
        o.m[r][3] = a.m[r][0] * b.m[0][3] + a.m[r][1] * b.m[1][3] + a.m[r][2] * b.m[2][3] + a.m[r][3];
    }
}
static vr::HmdMatrix34_t RotX34(float deg)
{
    float c = cosf(deg * kDeg), s = sinf(deg * kDeg);
    vr::HmdMatrix34_t m = {{ { 1, 0, 0, 0 }, { 0, c, -s, 0 }, { 0, s, c, 0 } }};
    return m;
}

// ------------------------------------------------------------------ poses
struct Pose { bool valid; V3 pos, F, R, U; };   // tracking space

static Pose ToPose(const vr::HmdMatrix34_t& m)
{
    Pose p;
    float yaw0, pos0[3];
    VR_RecenterBasis(yaw0, pos0);
    p.valid = true;
    p.F   = RotYaw(ToUE(-m.m[0][2], -m.m[1][2], -m.m[2][2]), -yaw0);
    p.R   = RotYaw(ToUE( m.m[0][0],  m.m[1][0],  m.m[2][0]), -yaw0);
    p.U   = RotYaw(ToUE( m.m[0][1],  m.m[1][1],  m.m[2][1]), -yaw0);
    V3 P  = ToUE(m.m[0][3], m.m[1][3], m.m[2][3]);
    p.pos = RotYaw(v3(P.x - pos0[0], P.y - pos0[1], P.z - pos0[2]), -yaw0);
    return p;
}

// ------------------------------------------------------------------ state
struct Hand {
    vr::TrackedDeviceIndex_t idx = vr::k_unTrackedDeviceIndexInvalid;
    bool connected = false;
    vr::VRControllerState_t st = {}, prev = {};
    bool haveTip = false; int tipTries = 0;
    vr::HmdMatrix34_t tip;
    Pose grip = {}, aim = {};
    V3 vel = { 0, 0, 0 }; bool velValid = false;     // m/s, tracking space (Unreal axes)
    vr::HmdMatrix34_t laserLocal = {}, laserWorld = {};   // the menus' laser pointer: its frame on the controller, and in
    bool laserOk = false;                                 // SteamVR's (seated) tracking space - raw, not recentred
};
static Hand  g_hand[2];                 // 0 = left, 1 = right (swapped if LeftHanded)
static float g_bodyYaw = 0.0f;          // radians, Unreal yaw
static bool  g_bodyYawInit = false;
static void* g_lastPC = nullptr;
static FVector g_bodyEye = { 0, 0, 0 };
static bool  g_haveEye = false;
static bool  g_tickSeen = false;
static DWORD g_lastTickMs = 0;
static void* g_viewActor = nullptr;
void Motion_SetViewActor(void* a) { g_viewActor = a; }
static bool g_scriptedNow = false;
static bool Turret_NoBody();                       // (turrets, at the end of this file)
void* Motion_BodyPawn()
{
    if (!g_cfg.showBody || !Motion_Active() || VR_InScreenMode() || g_scriptedNow) return nullptr;
    if (Turret_NoBody()) return nullptr;              // on a turret: no body (only your gloves) - always sitting, standing
                                                      // unless "Full body on turrets" is on
    return g_viewActor;
}
static void* g_hudActor = nullptr;
static bool  g_twoHanded = false;
static V3    g_twoDir = { 1, 0, 0 };   // smoothed barrel direction while braced (tracking space)
static float g_grabAlong = 0.25f;      // metres along the barrel where the support hand grabbed
static bool  g_twoHandle = false;      // ...on the gun's own handle for that hand (shotgun, heavy repeater)
static void* g_twoCfg = nullptr;       // ...of this gun
static void  Pulse(int hand, unsigned short us);

static void UpdateTwoHand();
static bool DualActive();                          // dual pistols: a second DC-15s in the left hand (see below)
static bool DualMode();
static void DualUpdate(float dt);
static double g_rightShotT = -10.0;                 // last shot of the game's (right) pistol, for its muzzle flash
// physical reloading (see the end of this file)
static void Reload_Input(float dt);                 // eject / pouch / insert, falling cells - once per frame
static void Reload_GameTick();                      // keeps the game's clip count in step with your cell - every game tick
static void Smg_GameTick();                         // the SMG: its clip model looked up, its latch's steam spawned
static void LeftFlash_GameTick();                   // dual pistols: the left pistol's muzzle flashes, once they're done
static void Sg_GameTick();                          // the shotgun: a spent case's effect spawned
static void Cc_GameTick();                          // the concussion rifle: its model looked up, its steam spawned
static void Bc_GameTick();                          // the bowcaster: its model looked up while its magazine bars are about
static void BcCharge_GameTick();                    // ...its charged shot without the zoom
static void Rl_GameTick();                          // the rocket launcher: its model looked up, its own rocket shells hidden
static void RlShellsHide();                         // ...those shells hidden (also every frame)
static void BcCharge_Input(bool fireHeld);          // ...its charge felt in the gun hand, its first-person glow hidden
static void* PawnWeapon();
static void HapticPulse(vr::IVRSystem* sys, vr::TrackedDeviceIndex_t idx, unsigned short us);   // (sent from a thread of its own)
static void Reload_Reset();                         // new level
static bool Reload_Manages();                       // the gun in your hand takes physical power cells
static bool Reload_CanFire();
static bool Sg_NeedsPump();                         // the shotgun's chamber is empty (but its tube isn't)
static void Reload_Dry();
static bool Reload_HoldsCell();                     // the free hand is holding (or inserting) a cell
static bool Reload_HoldsRound();                    // ...an anti-armour round (held at the fingertips)
static const float* Reload_HoldCurl();              // ...a Trandoshan magazine: the hand round it (thumb, index, grip), else null
static bool Reload_HandBusy();                      // ...or just let go of one
static bool g_braceBlock = false;                   // no two-handed brace until the free grip is let go after a reload
// holsters (see the end of this file)
struct WeaponCfg;
static bool Holster_On();                           // holsters are managing the weapon you have out now
static bool Holster_GunOut();                       // ...and it is in your hand (always true when they aren't)
static void Holster_Input(float dt);                // grabs and let-gos, once per frame
static void Holster_GameTick();                     // inventory, fast weapon swap - every game tick
static void Holster_Reset();                        // new level
static bool Holster_HandBusy(int hand);             // reaching into a holster / just grabbed or let go: not a punch
static bool Sign_HandBusy();                        // the free hand is making a squad hand signal (Y held): not a punch
static bool Revive_On();                            // hip-holstered bacta revive tool available
static bool Revive_Holding();                       // gun hand is manually holding the bacta revive tool
static bool BlHandle_Busy();                        // free hand is gripping the DC-17m blaster charging handle
static bool BlHandle_WantGrab();                    // free hand is near the locked-forward charging handle (takes priority over barrel/brace)
static int  CurSlot();
static bool HolsterPose(int s, void* weapon, int hand, struct V3& P, struct V3& F, struct V3& R, struct V3& U);
static void AnchorPose(WeaponCfg* w, float k, struct V3 Pt, struct V3 Ft, struct V3 Rt, struct V3 Ut, FVector& loc, FRotator& rot);
static bool g_lHold = false;                        // dual pistols + holsters: the other hand holds the second pistol
static DWORD g_useTapMs = 0;                        // (v161) when X (use) was last pressed - for the log: a press on a pickup
static const int kSlotOtherHip = 3;                 // (SL_LHIP)
static bool Reload_GunBar(bool& show, float& fill); // the charge bar on the seated cell
static void  Scope_Update();                         // sniper scope: is an eye at it (once per frame)
static bool  Scope_Engaged();                        // ...yes: the right stick zooms, no crosshair
static void  Scope_ZoomStep(int dir);
static float g_aimDist = 2000.0f;                    // world units down the barrel to what it points at
// physical attachments (after the holsters, at the end of this file)
static void Module_Input(float dt);                 // take / attach / pull off the DC-17m's modules - once per frame
static void Module_GameTick();                      // gets the game to switch mode once a module locks on / comes off
static void Module_ClearBareAndHeld();
static void Module_Reset();                         // new level
static bool Module_Busy();                          // the free hand has a module (or its squeeze went to one)
static bool Module_InHand();                        // ...holds one off the gun (no brace)
static bool Module_Pulling();                       // ...is pulling the one on the gun from a brace (the gun stays braced)
static bool Module_Gripping();                      // ...has hold of the blaster barrel on the gun (pulled away, it comes off)
static bool Module_BlocksFire();                    // a module is half on / coming off / the game is switching mode / the core is bare
static bool BareInHand();                           // the DC-17m you have out is the bare core (its blaster barrel off)
static bool BareCoreDrawn();                        // the DC-17m drawn right now is the bare core (blaster barrel off)
static bool Module_BareRifle(int group);            // the DC-17m in that mode is the bare core (holstered: drawn without its barrel)
static bool Module_KeptModel(int group, void** sm, void** def);   // ...it's kept in a module's mode with nothing on its core
static bool KeptInHand();                           // the DC-17m you have out is that: drawn as the bare core (its blaster empty)
// the Wookiee rocket launcher (with the physical reload, further down)
static bool RlIsLauncher(void* w);                  // the rocket launcher itself
static int  RlLockReticleOff();                     // its LockReticle (the helmet's lock-on ring round the middle of your view)
static bool RlLockRing(void* w, uint32_t baseCol, float& ring, uint32_t& col, bool* locking = nullptr);   // its lock-on, round the gun's crosshair
// physical grenades (at the end of this file)
static void Grenade_Input(float dt);                // take / arm / throw - once per frame, before everything that uses a grip
static void Grenade_GameTick();                     // the grenades you carry (inventory) - every game tick
static void Grenade_Reset();                        // new level
static bool Grenade_Busy(int hand);                 // that hand holds a grenade (or its squeeze went to one)
static bool Grenade_InHand(int hand);
static bool Grenade_ButtonOK();                     // the left trigger may throw the game's way now
static int  Grenade_Draws(struct HolsterDraw* out, int max);
static bool Module_RoundPose(bool& separate, struct V3& O, struct V3& F, struct V3& R, struct V3& U, float& k);   // the anti-armour
                                                    // launcher off the gun (separate) - and its round, if one is loaded
static int  Module_Draws(struct HolsterDraw* out, int max);
static void Module_Scan();                          // the DC-17m's three models (from the inventory scan)
// scavenger droids (at the end of this file)
static void Scav_Input(float dt);                   // grab one off your face / let go of it - once per frame, before
                                                    // everything else that uses a grip
static void Scav_GameTick(void* pc);                // on your face / tear it off / in your hand / thrown - every game tick
static void Scav_Reset();                           // new level (forget the droid without touching it)
static void Scav_ObjectsFreed(bool levelGone);      // the engine is freeing objects: forget the droid if it's one of them
static int  Scav_Phase();
static bool Scav_Holding(int hand);                 // that hand has the droid in it
static void ScRelinquish();                         // ...or let go of it, putting back what was changed on it
static bool Scav_HandBusy(int hand);                // that hand holds a droid (or its squeeze went to one)
static bool Scav_Struck(int hand, const struct V3* pts, int np, struct V3 dir);   // a knife / fist / gun strike touched the
                                                    // droid in your other hand
// turrets (at the end of this file)
static bool  Turret_Active();                       // you're manning a turret and its VR controls are on
static bool  Turret_FPView();                       // ...in the game's own first-person view of it (the AT-TE's cannon)
static bool  Turret_Holding(int hand);              // that hand has hold of the turret's gun
static bool  Turret_HoldingAny();
static bool  Turret_GlovePose(int hand, struct V3& p, struct V3& X, struct V3& Y, struct V3& Z);   // the glove on the gun
static void  Turret_Input(float dt);                // grips take hold of the gun / let go - once per frame
static void  Turret_Tick(void* pc, float dt, bool scripted);   // on one or not; the gun turned to your hands - every game tick
static void  Turret_Crosshair(void* pc);            // the crosshair where its shots go
static float Turret_Orbit(float d);                 // the right stick turning you round it while you hold it
static bool  Turret_LeftFires();                    // the left trigger fires it (that hand holds it)
static void  Turret_Stick(float lx);                // the left stick on it: a rail gun's run
static void  Turret_AfterGameTick();                // after the game's own tick (its turning sound)
static void  Turret_ObjectsFreed(bool levelGone);   // the engine freed objects (a level gone, the turret with it)
static void  Turret_Visibility(void* pc);           // the turret shown (its VR controls on) or hidden (the game's own view)
static float g_tuStrafe = 0.0f;                     // on a turret: the left stick's left / right (-1..1) - a rail gun's run
void* UE2_LoadClass(const char* path);
void* UE2_Spawn(void* spawner, void* cls, const FVector& loc, const FRotator& rot, void* owner = nullptr);
int   UE2_MakeName(const char* s);
bool  UE2_Destroy(void* actor);

// movement wanted this tick, in the aim (controller-yaw) frame: x = strafe right, y = forward
static float g_moveX = 0, g_moveY = 0;
static bool  g_moveOn = false;            // the left stick is moving you (this frame)...
static float g_moveStick = 0.0f;          // ...this way from where you look (radians, + = right; whatever it's relative to)...
static float g_moveWorldYaw = 0.0f;       // ...and this way in the world (radians)...
static float g_moveRoomYaw = 0.0f;        // ...and in your room (radians: the world's less the stick's turning)
static void* g_steerAimSet = nullptr;     // the full body's legs (BodySteer): the pawn whose bEnableAim RCVR turned on...
static void* g_steerSpdPawn = nullptr;    // ...and the pawn whose BackSpeedRatio it set, and that pawn's class
static void* g_steerSpdClass = nullptr;
static void  SteerSpeed(void* pawn, float a);
static int   g_offBaseY = -1, g_offStrafe = -1;
static bool  g_axesTried = false;

static bool  g_swallowBtns = false;         // the RCVR menu closed on a button: keep the buttons from the game until let go
void Motion_SwallowButtons() { g_swallowBtns = true; }
// weapon / fire origin
static void* g_weaponActor = nullptr;
static DWORD g_weaponSeenMs = 0;
static void* g_tpActor = nullptr;                     // its third-person model (Inventory.ThirdPersonActor), as last drawn
static int   g_offFireOffset = -2;      // Weapon.FPFireOffset (-2 = not looked up yet)
static int   g_offReticle = -1;         // Weapon.Reticle (game crosshair texture)
static int   g_offTargetType = -1;      // PlayerController.TargetType
static void* g_hideMat[2];              // crosshair textures to hide in the HUD
static void* g_hudReticle[3];           // ...and the helmet's own crosshairs (sniper, its recharge ring, Trandoshan roll)
static unsigned g_hideGen = 1;          // changes whenever that set changes (the wrapper-material cache)
static bool g_hudHit0 = false;                       // the helmet's sniper reticle has been caught and hidden
static bool IsHiddenTex(void* p)
{
    return p && (p == g_hideMat[0] || p == g_hideMat[1] || p == g_hudReticle[0] || p == g_hudReticle[1] || p == g_hudReticle[2]);
}

// calibration
static bool  g_calib = false;
static bool  g_calibToggleReq = false;
void Motion_ToggleCalibration() { g_calibToggleReq = true; }
static char  g_weaponName[64] = "";
// (v164) A gun to calibrate, and the controllers yours to do it with: not on the game's menus or a loading screen.
bool Motion_CanCalibrate() { return g_weaponName[0] && !VR_InScreenMode(); }
void Menu_CalibCard(bool on);                       // menu.cpp: the calibration's controls, on a card beside the gun
static char  g_mapName[64] = "?";

// ------------------------------------------------------------------ input injection
typedef int (__fastcall* InputEvent_t)(void* engine, void* edx, void* viewport, int key, int action, float delta);
static InputEvent_t g_inputEvent = nullptr;
void Motion_SetInputEvent(void* fn) { g_inputEvent = (InputEvent_t)fn; }

enum { IST_Press = 1, IST_Hold = 2, IST_Release = 3 };
enum {
    IK_LeftMouse = 0x01, IK_RightMouse = 0x02, IK_MiddleMouse = 0x04, IK_Enter = 0x0D, IK_Shift = 0x10, IK_Escape = 0x1B, IK_Space = 0x20,
    IK_Left = 0x25, IK_Up = 0x26, IK_Right = 0x27, IK_Down = 0x28, IK_Mouse4 = 0xC1, IK_Mouse5 = 0xC2, IK_WheelUp = 0xEC, IK_WheelDown = 0xED,
};
static bool  g_keyHeld[256];
static char  g_ctrlState[64] = "";       // the player controller's UnrealScript state (from PlayerTick)
static void* g_engine = nullptr;
static void* g_viewport = nullptr;

// Real Windows input (SendInput), so the game sees exactly what a keyboard/mouse would produce:
// its key-down table, held-key axes (W/A/S/D) and "onrelease" bindings (StopFire) all work.
// Only sent while the game window has focus, so nothing ever reaches another program.
static bool GameHasFocus()
{
    DWORD pid = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &pid);
    return pid == GetCurrentProcessId();
}
// SendInput, on a thread of its own: Windows hands each key and click to every low-level keyboard / mouse hook other
// programs have (chat, mouse and keyboard software, overlays) before it returns, and a slow one held the game's frame
// for 17-30 ms on each press and release - the menus' stutter. The keys go out in the order they were sent, a moment
// later; the game's frame never waits for them.
static HANDLE g_inThread = nullptr, g_inWake = nullptr;
static CRITICAL_SECTION g_inCs;
static INPUT  g_inQ[256];
static int    g_inHead = 0, g_inTail = 0;
static volatile LONG g_inSlowUs = 0, g_inSent = 0;   // the slowest SendInput (us) and the count, since the game thread looked
static bool   g_inFailed = false;

// ---- (v158) The game's window to the front. RCVR sends no key or click while another window is in front (Windows
// would hand them to it), and at the start of a session another often was: something else had the front as the game
// started (Steam, SteamVR, the headset's desktop app), and a game in fullscreen was even minimized. In the logs the
// laser's clicks and the controller's buttons did nothing for 8 to 24 s, until the player brought the game forward on
// the desktop. Now a click or a button meant for the game brings its window to the front first, as clicking it on the
// taskbar does. Windows lets a program do that only in some cases, so this thread (never the game's: the game's window
// gets the news between its frames) asks with its input joined for a moment to the window in front - Windows then takes
// the request as that window's own - or, if Windows still refuses, right after an Alt key press (to the window in
// front), which lets a window come forward as Alt+Tab does. Only while SteamVR says the headset is in use: never for a controller knocked on the desk while
// someone types in another program. The press that asked is dropped; the laser's click waits for the window (laser.cpp).
static volatile LONG g_frontWanted = 0, g_frontDone = 0;   // asked of this thread / its answer is in g_frontMsg
static char g_frontWhy[96], g_frontMsg[320];
static void ProgramOf(HWND h, char* out, size_t n)          // the program a window is from: its file's name, nothing more
{
    snprintf(out, n, "%s", h ? "another program" : "no window");
    if (!h) return;
    DWORD pid = 0; GetWindowThreadProcessId(h, &pid);
    HANDLE p = pid ? OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid) : nullptr;
    if (!p) return;
    char path[MAX_PATH]; DWORD len = MAX_PATH;
    if (QueryFullProcessImageNameA(p, 0, path, &len)) { const char* b = strrchr(path, '\\'); snprintf(out, n, "%s", b ? b + 1 : path); }
    CloseHandle(p);
}
static void FrontNow()                                       // (the keys' thread)
{
    HWND w = RCVR_GameWindow();
    if (!w || !IsWindow(w) || GameHasFocus()) return;
    if (HWND top = GetAncestor(w, GA_ROOT)) w = top;         // (the window Windows puts in front: the game's top one)
    HWND fg = GetForegroundWindow();
    char who[80]; ProgramOf(fg, who, sizeof(who));
    const bool mini = IsIconic(w) != 0;
    DWORD fgThread = fg ? GetWindowThreadProcessId(fg, nullptr) : 0, me = GetCurrentThreadId();
    const bool joined = fgThread && fgThread != me && AttachThreadInput(me, fgThread, TRUE);
    BOOL ok = SetForegroundWindow(w);
    if (joined) AttachThreadInput(me, fgThread, FALSE);
    bool alt = false;
    if (!ok) {                                               // (refused - the front hasn't moved: once more, straight after an
        alt = true;                                          //  Alt press, both its halves to the window in front)
        INPUT k[2] = {};
        k[0].type = k[1].type = INPUT_KEYBOARD;
        k[0].ki.wVk = k[1].ki.wVk = VK_MENU;
        k[1].ki.dwFlags = KEYEVENTF_KEYUP;
        SendInput(2, k, sizeof(INPUT));
        ok = SetForegroundWindow(w);
    }
    bool front = false;
    if (ok) {
        if (mini) ShowWindowAsync(w, SW_RESTORE);            // (a game in fullscreen comes back from the taskbar)
        for (int i = 0; i < 25 && !(front = GameHasFocus()); ++i) Sleep(20);   // (the game's thread takes it in between
    }                                                        //  its frames: up to half a second to see it there)
    if (front)
        snprintf(g_frontMsg, sizeof(g_frontMsg), "Window: the game's window brought to the front for %s - %s had the front%s%s",
                 g_frontWhy, who, mini ? ", the game's window was minimized" : "",
                 alt ? " (Windows let it through after an Alt key press)" : "");
    else if (ok)
        snprintf(g_frontMsg, sizeof(g_frontMsg), "Window: Windows took the request to bring the game's window to the front for %s "
                 "(%s had the front%s), but it wasn't there half a second later", g_frontWhy, who, mini ? ", the game's window minimized" : "");
    else
        snprintf(g_frontMsg, sizeof(g_frontMsg), "Window: Windows didn't let the game's window come to the front for %s (%s has "
                 "the front%s) - Alt+Tab to the game, or click it on the desktop", g_frontWhy, who, mini ? ", the game's window minimized" : "");
    InterlockedExchange(&g_frontDone, 1);
}
static DWORD WINAPI InputMain(void*)
{
    LARGE_INTEGER f; QueryPerformanceFrequency(&f);
    MSG m; PeekMessageA(&m, nullptr, 0, 0, PM_NOREMOVE);     // (a message queue of its own: AttachThreadInput needs one)
    for (;;) {
        WaitForSingleObject(g_inWake, INFINITE);
        if (InterlockedExchange(&g_frontWanted, 0)) FrontNow();
        for (;;) {
            INPUT in; bool have;
            EnterCriticalSection(&g_inCs);
            have = g_inHead != g_inTail;
            if (have) { in = g_inQ[g_inTail]; g_inTail = (g_inTail + 1) & 255; }
            LeaveCriticalSection(&g_inCs);
            if (!have) break;
            bool press = in.type == INPUT_KEYBOARD ? !(in.ki.dwFlags & KEYEVENTF_KEYUP)
                                                   : (in.mi.dwFlags & (MOUSEEVENTF_LEFTDOWN | MOUSEEVENTF_RIGHTDOWN | MOUSEEVENTF_MIDDLEDOWN |
                                                                       MOUSEEVENTF_XDOWN | MOUSEEVENTF_WHEEL)) != 0;
            if (press && !GameHasFocus()) continue;          // (another window came to the front meanwhile: never into it)
            LARGE_INTEGER a, b; QueryPerformanceCounter(&a);
            SendInput(1, &in, sizeof(in));
            QueryPerformanceCounter(&b);
            LONG us = (LONG)((b.QuadPart - a.QuadPart) * 1000000 / f.QuadPart);
            if (us > g_inSlowUs) InterlockedExchange(&g_inSlowUs, us);
            InterlockedIncrement(&g_inSent);
        }
    }
}
static bool InputThreadUp()
{
    if (!g_inThread && !g_inFailed) {
        InitializeCriticalSection(&g_inCs);
        g_inWake = CreateEventA(nullptr, FALSE, FALSE, nullptr);
        if (g_inWake) g_inThread = CreateThread(nullptr, 0, InputMain, nullptr, 0, nullptr);
        if (!g_inThread) { g_inFailed = true; Log("Input: no thread of its own for the keys - sent from the game's thread"); }
        else { SetThreadPriority(g_inThread, THREAD_PRIORITY_ABOVE_NORMAL); Log("Input: keys and clicks go to Windows from a thread of their own"); }
    }
    return g_inThread != nullptr;
}
void RCVR_BringGameToFront(const char* why)                 // (the game's thread; the keys' thread does it - see FrontNow)
{
    if (!RCVR_GameWindow() || GameHasFocus()) return;
    static DWORD last = 0;
    const DWORD now = GetTickCount();
    if (last && now - last < 1500) return;                   // (one go at a time: Windows takes a moment)
    last = now;
    const char* level = "";
    static int logs = 0;
    if (!VR_HeadsetInUse(&level)) {
        if (logs++ < 3) Log("Window: the game's window isn't in front - left where it is (%s): SteamVR says the headset is %s", why, level);
        return;
    }
    if (!VR_InputAvailable()) {
        if (logs++ < 3) Log("Window: the game's window isn't in front - left where it is (%s): SteamVR has given the controllers to "
                            "something else (its dashboard)", why);
        return;
    }
    if (!InputThreadUp()) {
        if (logs++ < 3) Log("Window: the game's window isn't in front, and can't be brought there (%s): no thread of RCVR's to ask Windows", why);
        return;
    }
    snprintf(g_frontWhy, sizeof(g_frontWhy), "%s", why);
    InterlockedExchange(&g_frontWanted, 1);
    SetEvent(g_inWake);
}
static void FrontLog()                                       // (the game's thread, each frame: the keys' thread's answer)
{
    if (!InterlockedExchange(&g_frontDone, 0)) return;
    static int logs = 0;
    if (logs++ < 12) Log("%s", g_frontMsg);
}
static void QueueInput(const INPUT& in)
{
    InputThreadUp();
    bool queued = false;
    if (g_inThread) {
        EnterCriticalSection(&g_inCs);
        int next = (g_inHead + 1) & 255;
        if (next != g_inTail) { g_inQ[g_inHead] = in; g_inHead = next; queued = true; }
        LeaveCriticalSection(&g_inCs);
        if (queued) SetEvent(g_inWake);
    }
    if (!queued) { INPUT c = in; SendInput(1, &c, sizeof(c)); }   // (no thread, or 255 keys waiting: the old way)
}
static void Motion_HapticStats();         // (below, with the vibration's thread)
// The game thread, every 5 s or so: what the key thread saw (the slowest hand-over), logged when it was slow.
void Motion_InputStats()
{
    LONG us = InterlockedExchange(&g_inSlowUs, 0), n = InterlockedExchange(&g_inSent, 0);
    static int logs = 0;
    if (n && us > 8000 && logs < 12) {
        ++logs;
        Log("Input: the slowest of %ld keys / clicks took %.0f ms to go through Windows (another program's keyboard or mouse "
            "hook) - on the keys' own thread, so the game didn't wait for it", (long)n, us / 1000.0);
    }
    Motion_HapticStats();
}
static void SendRaw(int key, bool down)
{
    INPUT in = {};
    if (key == IK_LeftMouse || key == IK_RightMouse || key == IK_MiddleMouse) {
        in.type = INPUT_MOUSE;
        in.mi.dwFlags = key == IK_LeftMouse  ? (down ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP)
                      : key == IK_RightMouse ? (down ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_RIGHTUP)
                                             : (down ? MOUSEEVENTF_MIDDLEDOWN : MOUSEEVENTF_MIDDLEUP);
    } else if (key == IK_Mouse4 || key == IK_Mouse5) {           // (the side buttons: a player's own binding - bindings.cpp)
        in.type = INPUT_MOUSE;
        in.mi.dwFlags = down ? MOUSEEVENTF_XDOWN : MOUSEEVENTF_XUP;
        in.mi.mouseData = key == IK_Mouse4 ? XBUTTON1 : XBUTTON2;
    } else if (key == IK_WheelUp || key == IK_WheelDown) {
        if (!down) return;
        in.type = INPUT_MOUSE;
        in.mi.dwFlags = MOUSEEVENTF_WHEEL;
        in.mi.mouseData = (DWORD)(key == IK_WheelUp ? WHEEL_DELTA : -WHEEL_DELTA);
    } else {
        in.type = INPUT_KEYBOARD;
        in.ki.wScan = (WORD)MapVirtualKeyA((UINT)key, 0 /*MAPVK_VK_TO_VSC*/);
        in.ki.dwFlags = KEYEVENTF_SCANCODE | (down ? 0 : KEYEVENTF_KEYUP);
        // the keys that share a scan code with the number pad's (or the right Ctrl with the left): the extended ones
        if ((key >= 0x21 && key <= 0x28) || key == 0x2D || key == 0x2E || key == 0x6F || key == 0x90 || key == 0xA3)
            in.ki.dwFlags |= KEYEVENTF_EXTENDEDKEY;
    }
    QueueInput(in);
}
static DWORD g_tapUntil[256];
static void HoldKey(int key, bool down)
{
    if (key <= 0 || key > 255 || g_keyHeld[key] == down) return;
    if (down && !GameHasFocus()) return;           // never press keys into another window
    g_keyHeld[key] = down;
    SendRaw(key, down);
}
// Short press: held ~60 ms so the game's input polling can't miss it.
static void TapKey(int key)
{
    if (key == IK_WheelUp || key == IK_WheelDown) { if (GameHasFocus()) SendRaw(key, true); return; }
    if (key <= 0 || key > 255) return;
    HoldKey(key, true);
    g_tapUntil[key] = GetTickCount() + 60;
}
static void ServiceTaps()
{
    DWORD now = GetTickCount();
    for (int k = 1; k < 256; ++k)
        if (g_tapUntil[k] && now >= g_tapUntil[k]) { g_tapUntil[k] = 0; HoldKey(k, false); }
}
static void ReleaseAll() { for (int k = 1; k < 256; ++k) { g_tapUntil[k] = 0; if (g_keyHeld[k]) HoldKey(k, false); } }

// ------------------------------------------------------------------ controller buttons
static bool Btn(const vr::VRControllerState_t& s, vr::EVRButtonId b) { return (s.ulButtonPressed & vr::ButtonMaskFromId(b)) != 0; }
static bool Trigger(const vr::VRControllerState_t& s, bool wasDown) { return s.rAxis[1].x > (wasDown ? 0.35f : 0.6f); }
static bool Grip(const vr::VRControllerState_t& s, bool wasDown)
{
    return Btn(s, vr::k_EButton_Grip) || s.rAxis[2].x > (wasDown ? 0.35f : 0.6f);
}
struct Edge { bool down = false; bool pressed = false; bool released = false;
    void set(bool now) { pressed = now && !down; released = !now && down; down = now; } };

static Edge eRTrig, eRGrip, eA, eB, eRClick, eLTrig, eLGrip, eX, eY, eLClick, eRUp, eRDown, eRLeft, eRRight;

// Guns with a handle for the other hand (kSocketFits lgrip): from your gun hand's grip point to the middle of that
// handle, in metres along the gun's axes (x forward, y right, z up) - where GunWorldHand puts the gun. False for
// other guns (and left-handed play: the game's handle hand is the left).
struct WeaponCfg;
static bool LeftHandleVec(WeaponCfg* w, V3& hv);
extern float g_sgPumpM, g_sgPumpW;                  // (the shotgun's pump: its slide back, metres / world units - on which gun)
extern void* g_sgPumpCfg;
static bool Sg_BlocksBrace();
static bool Cc_BlocksBrace();
static V3 HandleDirFrom(V3 F, V3 R, V3 U, V3 hv) { return norm(add(add(mul(F, hv.x), mul(R, hv.y)), mul(U, hv.z))); }
static bool UnderGun(WeaponCfg* w, V3 tpos, float reach = 1.0f);   // a point (tracking space) is under the gun, as a hand
                                                                    // holding it from below (reach: its zone that many times as big)
static int  UnderGunTest(WeaponCfg* w, V3 tpos, float* above, float* side, float reach = 1.0f);   // ...the same, quietly
static WeaponCfg* HeldCfg();
static WeaponCfg* DrawnCfg();
static void TrimAxes(const WeaponCfg* w, float ms, V3& F, V3& R, V3& U);
static bool GunFrameAxes(const WeaponCfg* w, int hand, bool brace, V3& F, V3& R, V3& U);

// Two-handed grip, once per frame. Squeeze the other grip with that hand near the front of the gun
// to grab it; it stays locked to that spot on the gun until you let go (or pull your hands far apart).
// The shotgun and the heavy repeater have a handle for that hand: there you grab the handle itself.
// The DC-17m (in every mode) is held from below: the brace only takes if your hand is under the gun.
// Two-handed reach (TwoHandReach, v155) makes the zone where the hand takes hold that many times as big - and lets it
// stray that much further (never less than before) before it lets go; TwoHandKeep: it doesn't let go until the grip is.
static float TwoHandReachK() { float r = g_cfg.twoHandReach * 0.01f; return r < 0.5f ? 0.5f : r > 4.0f ? 4.0f : r; }
static void UpdateTwoHand()
{
    const float rk = TwoHandReachK(), rkOut = rk > 1.0f ? rk : 1.0f;
    Hand& rh = g_hand[1]; Hand& lh = g_hand[0];
    if (!g_cfg.twoHanded || !rh.aim.valid || !lh.grip.valid || DualMode() || !Holster_GunOut() || Turret_Active() || Revive_Holding()) { g_twoHanded = false; return; }
    if (BlHandle_Busy() || BlHandle_WantGrab()) { g_twoHanded = false; return; }   // gripping / reaching for the DC-17m charging handle
    if (Sg_BlocksBrace() || Cc_BlocksBrace()) { g_twoHanded = false; return; }   // the shotgun rolled over for shells (its handle
                                                                                  // is up there), the concussion rifle broken open
    if ((Module_Busy() && !Module_Pulling()) || Grenade_Busy(0) || Scav_HandBusy(0)) { g_twoHanded = false; return; }   // that
                                                            // hand holds an attachment module, a grenade or a droid
                                                            // (pulling one off from a brace keeps the brace)
    if (Reload_HoldsCell() || g_braceBlock) {          // that hand is reloading (or still squeezing after it)
        if (!eLGrip.down) g_braceBlock = false;
        g_twoHanded = false; return;
    }
    V3 rel = sub(lh.grip.pos, rh.grip.pos);
    float L = len(rel);
    WeaponCfg* cw = HeldCfg();
    V3 hv; bool handleGun = cw && LeftHandleVec(cw, hv);
    V3 F1, R1, U1;                          // the gun's barrel as your gun hand alone holds it (its calibration's turns in)
    if (!GunFrameAxes(DrawnCfg(), 1, false, F1, R1, U1)) { F1 = rh.aim.F; }
    if (!g_twoHanded) {
        if (!eLGrip.down) return;
        V3 F = F1;
        if (handleGun) {                    // the gun's own handle: grab it there (where it is with the gun as you hold it)
            V3 H = add(rh.grip.pos, add(add(mul(rh.aim.F, hv.x), mul(rh.aim.R, hv.y)), mul(rh.aim.U, hv.z)));
            if (len(sub(lh.grip.pos, H)) < 0.15f * rk) {
                g_twoHanded = true; g_twoHandle = true; g_twoCfg = cw;
                g_twoDir = L > 1e-3f ? mul(rel, 1.0f / L) : HandleDirFrom(rh.aim.F, rh.aim.R, rh.aim.U, hv);
                Pulse(0, 2500);
            }
            return;
        }
        float along = dot(rel, F);
        float perp = len(sub(rel, mul(F, along)));
        // grab when squeezing (or already squeezing and moving in) near the front of the gun
        if (along > 0.06f && along < 0.70f * rkOut && perp < (0.16f + 0.10f * along) * rk) {
            if (cw && strstr(g_weaponName, "DC17m") && !UnderGun(cw, lh.grip.pos, rk)) return;   // the DC-17m: only from below
            g_twoHanded = true; g_twoHandle = false; g_twoCfg = cw;
            g_grabAlong = along < 0.10f ? 0.10f : along > 0.45f ? 0.45f : along;
            g_twoDir = L > 1e-3f ? mul(rel, 1.0f / L) : F;
            Pulse(0, 2500);
        }
        return;
    }
    if (!eLGrip.down) { g_twoHanded = false; return; }
    if (g_twoHandle != handleGun || (g_twoHandle && (void*)cw != g_twoCfg)) { g_twoHanded = false; return; }   // the gun changed
    if (L < 0.04f) { if (!g_cfg.twoHandKeep) g_twoHanded = false; return; }         // hands together (kept: its way as it was)
    if (L > 0.95f * rkOut && !g_cfg.twoHandKeep) { g_twoHanded = false; return; }   // hands far apart
    V3 target = mul(rel, 1.0f / L);
    V3 ref = g_twoHandle ? HandleDirFrom(rh.aim.F, rh.aim.R, rh.aim.U, hv) : F1;
    const float off = 50.0f * rkOut > 85.0f ? 85.0f : 50.0f * rkOut;
    if (dot(target, ref) < cosf(off * kDeg) && !g_cfg.twoHandKeep) { g_twoHanded = false; return; }   // hand went off to the
                                                                                                         // side: let go
    g_twoDir = norm(add(mul(g_twoDir, 0.35f), mul(target, 0.65f)));                     // light smoothing, no lag feel
}

// ------------------------------------------------------------------ per-weapon offsets
// mf/mu: which mesh axis is the barrel / the top of the gun (0=+X 1=-X 2=+Y 3=-Y 4=+Z 5=-Z, -1 = not known yet)
struct WeaponCfg;
static void BBoxAxes(void* tp, WeaponCfg* w);
struct WeaponCfg { char name[64]; float gx, gy, gz, pitch, yaw, roll, scale; int mf, mu; bool autoAxes; bool bboxTried; bool haveBox, userSized, sizeLogged; float bmin[3], bmax[3]; void* sm; const uint8_t* verts; int nVerts, vStride; bool vertsTried; bool handleTried, haveHandle; float handleA, handleU, handleLo;
                  bool socket; float sockS, sockT[3], rawMin[3], rawMax[3]; float* sockVerts; int sockGrip;
                  int sockLGrip; float sockL[3];
                  void* underSm; int underIdx;      // (its underside from the game's model: g_art.under[underIdx], for that mesh)
                  bool muzzleTried, haveMuzzle; float muzF, muzR, muzU;      // (its muzzle, from its vertices: GunMuzzle)
                  float base; };      // its own size - yours ('Held gun size'), or the game's proportions - before Gun size
static WeaponCfg g_wcfg[48];
// Gun size (every gun), v155: the third-person models in your hands and holsters, that many times their own size.
// (Before, "Default gun size (new guns)" only set the size a gun started at before it was sized to the game's
// proportions - which every gun of the game is: it changed nothing you could see.)
static float GunMul(const WeaponCfg* w) { return strncmp(w->name, "3P.", 3) == 0 ? g_cfg.gunSize : 1.0f; }
static int       g_numWcfg = 0;

static WeaponCfg* GetWeaponCfg(const char* name)
{
    for (int i = 0; i < g_numWcfg; ++i) if (strcmp(g_wcfg[i].name, name) == 0) return &g_wcfg[i];
    if (g_numWcfg >= 48) return &g_wcfg[0];
    WeaponCfg* w = &g_wcfg[g_numWcfg++];
    snprintf(w->name, sizeof(w->name), "%s", name);
    char sec[96]; snprintf(sec, sizeof(sec), "Weapon.%s", name);
    auto rd = [&](const char* k, float d) {
        char buf[32];
        GetPrivateProfileStringA(sec, k, "", buf, sizeof(buf), g_iniPath);
        return RCVR_ParseFloat(buf, d);
    };
    bool tp = strncmp(name, "3P.", 3) == 0;      // third-person weapon model: origin is already at the grip
    w->gx = rd("GripForward", tp ? 0.0f : g_cfg.gripForward);
    w->gy = rd("GripRight",   tp ? 0.0f : g_cfg.gripRight);
    w->gz = rd("GripUp",      tp ? 0.0f : g_cfg.gripUp);
    w->pitch = rd("Pitch", 0); w->yaw = rd("Yaw", 0); w->roll = rd("Roll", 0);
    w->base = rd("Scale", tp ? g_cfg.thirdPersonScale : 1.0f);
    w->scale = w->base * GunMul(w);
    w->mf = (int)rd("MeshForward", -1); w->mu = (int)rd("MeshUp", -1);
    w->autoAxes = tp && (w->mf < 0 || w->mu < 0);
    w->bboxTried = false; w->haveBox = false; w->sizeLogged = false; w->sm = nullptr; w->verts = nullptr; w->nVerts = 0; w->vStride = 0; w->vertsTried = false; w->handleTried = false; w->haveHandle = false;
    w->muzzleTried = false; w->haveMuzzle = false;
    w->userSized = rd("UserSize", 0) > 0.5f;
    const bool turned = w->pitch != 0.0f || w->yaw != 0.0f || w->roll != 0.0f;
    Log("Weapon '%s': grip offset fwd %.1f right %.1f up %.1f, trim pitch %.1f yaw %.1f roll %.1f, scale %.2f%s%s",
        name, w->gx, w->gy, w->gz, w->pitch, w->yaw, w->roll, w->scale, w->autoAxes ? ", orientation: automatic" : "",
        !turned ? "" : g_cfg.aimFollowsGun ? " - your aim turns with it" : " - the aim stays on the controller (AimFollowsGun=0)");
    return w;
}
static void SaveWeaponCfg(const WeaponCfg* w)
{
    char sec[96]; snprintf(sec, sizeof(sec), "Weapon.%s", w->name);
    auto wr = [&](const char* k, float v) { char b[32]; snprintf(b, sizeof(b), "%.2f", v); WritePrivateProfileStringA(sec, k, b, g_iniPath); };
    wr("GripForward", w->gx); wr("GripRight", w->gy); wr("GripUp", w->gz);
    wr("Pitch", w->pitch); wr("Yaw", w->yaw); wr("Roll", w->roll); wr("Scale", w->base);
    if (w->userSized) wr("UserSize", 1.0f);
    if (w->mf >= 0 && w->mu >= 0) { wr("MeshForward", (float)w->mf); wr("MeshUp", (float)w->mu); }
    const bool turned = w->pitch != 0.0f || w->yaw != 0.0f || w->roll != 0.0f;
    Log("Saved [%s] grip fwd %.1f right %.1f up %.1f, pitch %.1f yaw %.1f roll %.1f%s",
        sec, w->gx, w->gy, w->gz, w->pitch, w->yaw, w->roll,
        !turned ? "" : g_cfg.aimFollowsGun ? " - your aim turns with the gun (shots and crosshair down its barrel)"
                                           : " - the aim stays on the controller (AimFollowsGun=0)");
}

static void Pulse(int hand, unsigned short us)
{
    vr::IVRSystem* sys = VR_System();
    if (g_cfg.haptics && sys && g_hand[hand].connected) HapticPulse(sys, g_hand[hand].idx, us);
}

// ------------------------------------------------------------------ hands
static void UpdateHand(int i, vr::ETrackedControllerRole role)
{
    vr::IVRSystem* sys = VR_System();
    Hand& h = g_hand[i];
    vr::TrackedDeviceIndex_t idx = sys ? sys->GetTrackedDeviceIndexForControllerRole(role) : vr::k_unTrackedDeviceIndexInvalid;
    if (idx != h.idx) { h.idx = idx; h.haveTip = false; h.tipTries = 0; }
    h.prev = h.st;
    h.connected = idx != vr::k_unTrackedDeviceIndexInvalid && sys->GetControllerState(idx, &h.st, sizeof(h.st));
    h.laserOk = false;
    if (!h.connected) { h.grip.valid = h.aim.valid = false; memset(&h.st, 0, sizeof(h.st)); return; }

    const vr::TrackedDevicePose_t& p = VR_Poses()[idx];
    if (!p.bPoseIsValid) { h.grip.valid = h.aim.valid = false; return; }

    // Aiming pose: the controller's "tip" component when the driver provides it, else a pitch offset.
    if (!h.haveTip && h.tipTries < 20 && vr::VRRenderModels()) {
        ++h.tipTries;
        char model[256] = {};
        sys->GetStringTrackedDeviceProperty(idx, vr::Prop_RenderModelName_String, model, sizeof(model));
        vr::RenderModel_ControllerMode_State_t mode = {};
        vr::RenderModel_ComponentState_t comp = {};
        if (model[0] && vr::VRRenderModels()->GetComponentState(model, "tip", &h.st, &mode, &comp)) {
            h.tip = comp.mTrackingToComponentLocal;
            h.haveTip = true;
            Log("Controller %s (%s): using its 'tip' pose for aiming", i ? "right" : "left", model);
        } else if (h.tipTries == 20) {
            Log("Controller %s (%s): no 'tip' pose - using AimPitch %.0f degrees", i ? "right" : "left", model, g_cfg.aimPitch);
        }
    }
    vr::HmdMatrix34_t aimM, tipM = h.haveTip ? h.tip : RotX34(0);
    vr::HmdMatrix34_t trim = RotX34(g_cfg.aimPitch);
    vr::HmdMatrix34_t tmp;
    Mul34(p.mDeviceToAbsoluteTracking, tipM, tmp);
    Mul34(tmp, trim, aimM);

    h.grip = ToPose(p.mDeviceToAbsoluteTracking);
    h.aim  = ToPose(aimM);
    // the laser pointer (menus): from the controller's 'tip' as SteamVR's own pointer, else along the gun's aim
    h.laserLocal = h.haveTip ? h.tip : trim;
    Mul34(p.mDeviceToAbsoluteTracking, h.laserLocal, h.laserWorld);
    h.laserOk = true;
    h.aim.pos = h.grip.pos;                  // aim from the hand; the gun mesh offset handles the barrel
    {   // controller velocity from SteamVR (no frame-to-frame jitter), into the recentred tracking frame
        float yaw0, pos0[3]; VR_RecenterBasis(yaw0, pos0);
        h.vel = RotYaw(ToUE(p.vVelocity.v[0], p.vVelocity.v[1], p.vVelocity.v[2]), -yaw0);
        h.velValid = true;
    }
}

// The gun's axes (tracking space): F down its barrel, R its right, U its top. hand 1: the gun hand - brace: with
// two-handed bracing as it is now; hand 0: the second pistol (dual pistols). w: the gun whose calibration trims turn the
// hand's axes into the gun's (mirrored for the second pistol); null: the hand's own axes, the controller's aim.
// The gun drawn in your hand and its aim both come from here (GunAxes): before v150 the aim was always the hand's own,
// so a gun turned in your hand with F12 no longer pointed where its shots went.
static bool GunFrameAxes(const WeaponCfg* w, int hand, bool brace, V3& F, V3& R, V3& U)
{
    if (hand != 1) {
        const Hand& lh = g_hand[0];
        if (!lh.aim.valid) return false;
        F = lh.aim.F; R = lh.aim.R; U = lh.aim.U;
        if (w) TrimAxes(w, -1.0f, F, R, U);
        return true;
    }
    Hand& rh = g_hand[1];
    if (!rh.aim.valid) return false;
    F = rh.aim.F; R = rh.aim.R; U = rh.aim.U;
    WeaponCfg* cw; V3 hv;
    if (brace && g_twoHanded && g_twoHandle && (cw = HeldCfg()) != nullptr && LeftHandleVec(cw, hv)) {
        // braced on the gun's own handle: the gun turns (as little as it can) so that the line from your gun hand to
        // its handle points at your other hand - roll still mostly from the gun hand
        V3 hw = HandleDirFrom(F, R, U, hv), d = g_twoDir;
        V3 ax = v3(hw.y * d.z - hw.z * d.y, hw.z * d.x - hw.x * d.z, hw.x * d.y - hw.y * d.x);
        float s = len(ax), c = dot(hw, d);
        if (s > 1e-5f) {
            ax = mul(ax, 1.0f / s);
            float a = atan2f(s, c);
            F = RotAxis(F, ax, a); R = RotAxis(R, ax, a); U = RotAxis(U, ax, a);
        }
        if (w) TrimAxes(w, 1.0f, F, R, U);           // (the handle was found in the hand's axes: the trims after the turn)
    } else {
        if (w) TrimAxes(w, 1.0f, F, R, U);
        if (brace && g_twoHanded && !g_twoHandle) {   // braced: the barrel points from the gun hand to the support hand
            F = g_twoDir;                             // (the gun's barrel, as turned in your hand: before v150 the
                                                      //  hand's, and the gun's own trims then turned it off that line)
            R = norm(sub(R, mul(F, dot(R, F))));      // roll still comes from the gun hand
            U = norm(sub(sub(U, mul(F, dot(U, F))), mul(R, dot(U, R))));
        }
    }
    return true;
}
// The aim (tracking space): down the barrel of the gun in your hand as it's drawn, turned by its calibration too
// (AimFollowsGun; off: the controller's own aim, as before v150), with two-handed bracing. The shots, the crosshair,
// the scope and the way the game faces you all go by it.
static bool GunAxes(V3& F, V3& R, V3& U) { return GunFrameAxes(g_cfg.aimFollowsGun ? DrawnCfg() : nullptr, 1, true, F, R, U); }
// ...the second pistol's (dual pistols)
static bool LeftAimAxes(V3& F, V3& R, V3& U) { return GunFrameAxes(g_cfg.aimFollowsGun ? DrawnCfg() : nullptr, 0, false, F, R, U); }

static float g_liftNow = 0.0f;                 // crouching for real: the view's lift (Motion_CameraLift) - your hands go with it
static bool  g_ownView = false;                // ...and whether this is your own commando's view (Motion_CameraLift)
bool Motion_OwnView() { return g_ownView; }
// How much the pawn's facing (set each tick from your gun's aim) says where you're going: a gun out in your hand and
// held fairly level (1); holstered, or pointed up or down, its aim says nothing about where you face (0).
float Motion_AimFacing()
{
    V3 F, R, U;
    if (!Holster_GunOut() || !GunAxes(F, R, U)) return 0.0f;
    float fz = F.z, c = sqrtf(fmaxf(0.0f, 1.0f - fz * fz));                // (cos of the aim's pitch)
    float w = (c - 0.3f) / 0.4f;
    return w < 0.0f ? 0.0f : w > 1.0f ? 1.0f : w;
}
static V3 ToWorldPos(V3 tpos)
{
    V3 w = mul(RotYaw(tpos, g_bodyYaw), g_cfg.worldScale);
    return v3(g_bodyEye.X + w.x, g_bodyEye.Y + w.y, g_bodyEye.Z + w.z + VR_HeightOffsetM() * g_cfg.worldScale + g_liftNow);
}
static V3 ToWorldDir(V3 d) { return RotYaw(d, g_bodyYaw); }

// ------------------------------------------------------------------ public
float Motion_BodyYaw() { return g_bodyYaw; }

bool Motion_Active()
{
    int lo, ro;
    return g_cfg.motionControls && VR_Ready() && VR_RecenterValid() && g_hand[1].aim.valid &&
           g_tickSeen && GetTickCount() - g_lastTickMs < 3000 && UE2_ActorOffsets(lo, ro) && g_bodyYawInit;
}

// ---- crouching for real: get your head CrouchDepth below where you recentred and the game's crouch is held for you
// (its smaller collision, its crouched walk; the full body's knees bend all the way down). The game's crouched eye
// height is taken back out of the view (Motion_CameraLift), so you see from where your head really is.
static bool  g_physCrouch = false;
static DWORD g_physCrouchEndMs = 0;           // let go: the view keeps its lift while the game stands back up
static float g_standEyeH = 0.0f;              // the game's eye height above the floor, standing (learnt as you play)
static bool  g_crouchToggle = false;          // the left stick click's crouch (the game's own lower view)
static bool  ObjIs(void* obj, const char* sub);
static double NowSec();
// Your own view in the game: not a scripted scene, down, a menu, or head tracking gone. (The hands' tracking doesn't
// matter - a controller losing sight doesn't stand you up.)
static bool InOwnView()
{
    int lo, ro;
    return g_cfg.motionControls && VR_Ready() && VR_RecenterValid() && g_tickSeen && GetTickCount() - g_lastTickMs < 3000 &&
           UE2_ActorOffsets(lo, ro) && !g_scriptedNow && !VR_InScreenMode();
}
// ...and walking about in it (a droid on your face, reviving a squadmate or using a panel too: the game keeps its crouch
// through those)
static bool InWalkingView()
{
    return InOwnView() && (!g_ctrlState[0] || strstr(g_ctrlState, "Walking") || strstr(g_ctrlState, "Possessed") || strstr(g_ctrlState, "UsingItem"));
}
static void PhysCrouchEnd(bool ease)
{
    if (g_physCrouch && ease) g_physCrouchEndMs = GetTickCount() + 1500;
    if (!ease) g_physCrouchEndMs = 0;
    g_physCrouch = false;
}
static void PhysCrouchUpdate()
{
    bool want = false;
    if (g_cfg.physicalCrouch && InWalkingView()) {
        float z = VR_HeadCrouchZ(), d = g_cfg.crouchDepth;   // (below your own standing height once calibrated, else below where you recentred)
        want = g_physCrouch ? z < -(d - 0.10f) : z < -d;
    }
    if (want != g_physCrouch) {
        static int logs = 0;
        if (logs++ < 10) Log("Crouch for real: %s (head %.2f m below %s)", want ? "you're down - the game crouches" : "you're up - the game stands",
                             -VR_HeadCrouchZ(), VR_RealHeightOn() ? "your standing height" : "where you recentred");
        if (want) { g_physCrouch = true; g_physCrouchEndMs = 0; }
        else PhysCrouchEnd(true);
    }
}
float Motion_CameraLift(const FVector& cam)
{
    static uint64_t frame = ~0ull;
    uint64_t f = VR_FrameIndex();
    if (f == frame) return g_liftNow;
    frame = f;
    static double lastT = 0.0;
    double t = NowSec();
    float dt = lastT > 0.0 ? (float)(t - lastT) : 0.0f;
    lastT = t;
    if (dt < 0.0f) dt = 0.0f; if (dt > 0.25f) dt = 0.25f;
    static int offCH = -2, offPhys = -2;
    if (offCH == -2) { offCH = UE2_PropOffsetIn("Actor", "CollisionHeight"); if (offCH < 0x28 || offCH > 0x2000) offCH = -1; }
    if (offPhys == -2) { offPhys = UE2_PropOffsetIn("Actor", "Physics"); if (offPhys < 0x28 || offPhys > 0x2000) offPhys = -1; }
    int lo, ro;
    void* pawn = g_viewActor;
    static bool floorFresh = false;
    if (!pawn || offCH < 0 || !UE2_ActorOffsets(lo, ro) || IsBadReadPtr((uint8_t*)pawn + offCH, 4) || !InOwnView()) {
        PhysCrouchEnd(false);                            // (down, a scene, a menu: the game's own view, at once)
        g_liftNow = 0.0f; floorFresh = false; g_ownView = false;
        return 0.0f;
    }
    g_ownView = ObjIs(pawn, "Commando");
    float ch = *(float*)((uint8_t*)pawn + offCH);
    float floorZ = ((FVector*)((uint8_t*)pawn + lo))->Z - ch;
    bool walking = offPhys < 0 || IsBadReadPtr((uint8_t*)pawn + offPhys, 1) || *((uint8_t*)pawn + offPhys) == 1;   // PHYS_Walking
    // the floor as the game's view follows it: a stair step is eased in over ~0.1 s, as the game eases its eye height
    // (only on foot - the game doesn't ease it in the air - and from scratch after anything else)
    static float floorS = 0.0f; static void* floorPawn = nullptr;
    if (!floorFresh || pawn != floorPawn || !walking || fabsf(floorZ - floorS) > 64.0f) { floorPawn = pawn; floorS = floorZ; }
    else floorS += (floorZ - floorS) * fminf(1.0f, 10.0f * dt);
    floorFresh = true;
    float eyeH = cam.Z - floorS;
    DWORD nowMs = GetTickCount();
    bool recovering = g_physCrouchEndMs && nowMs < g_physCrouchEndMs;
    static void* chPawn = nullptr; static float maxCH = 0.0f;           // (the game standing: its full collision height)
    if (pawn != chPawn) { chPawn = pawn; maxCH = 0.0f; }
    if (ch > maxCH && ch < 500.0f) maxCH = ch;
    float want = 0.0f;
    if (g_crouchToggle) want = 0.0f;                     // the stick's crouch: the game's lower view, as before
    else if (!g_physCrouch && !recovering) {
        if (walking && InWalkingView() && eyeH > 10.0f && eyeH < 500.0f && ch > 0.95f * maxCH && ObjIs(pawn, "Commando"))
            g_standEyeH = g_standEyeH > 0.0f ? g_standEyeH + (eyeH - g_standEyeH) * 0.05f : eyeH;
    } else if (g_standEyeH > 0.0f) {
        want = g_standEyeH - eyeH;
        if (want < 0.0f) want = 0.0f;
        if (want > 0.8f * g_standEyeH) want = 0.8f * g_standEyeH;
        if (!g_physCrouch && want < 1.0f) g_physCrouchEndMs = 0;      // the game is standing again
        static int logs = 0;
        if (g_physCrouch && want > 5.0f && logs++ < 3) Log("Crouch for real: the game's crouched view is %.0f units lower - lifted back to your own height", want);
    }
    // The game's own eye is followed as it moves (it eases into and out of its crouch); a jump - the stick's crouch
    // toggled while you're down, or the game unable to stand back up - is eased over (5 m/s).
    float maxStep = 5.0f * g_cfg.worldScale * dt;
    if (want > g_liftNow + maxStep) g_liftNow += maxStep;
    else if (want < g_liftNow - maxStep) g_liftNow -= maxStep;
    else g_liftNow = want;
    return g_liftNow;
}
float Motion_StandEyeHeight() { return g_standEyeH; }   // (game units above the floor; 0 until learnt)


void Motion_SetBodyEye(const FVector& eye)
{
    g_bodyEye = eye; g_haveEye = true;
    // While a scripted scene runs, note where the game camera is (shows whether the rappel moves us).
    static DWORD next = 0; static int n = 0;
    if (g_scriptedNow && n < 40 && GetTickCount() >= next) {
        next = GetTickCount() + 1000; ++n;
        Log("Scripted scene: game camera at %.0f %.0f %.0f", eye.X, eye.Y, eye.Z);
    }
}
void Motion_SetHudActor(void* hud) { g_hudActor = hud; }

// ------------------------------------------------------------------ physical melee
// Punch or slash with the free hand (or swing the gun hand hard) and the game's melee hit lands at once,
// in the direction you struck: the wrist knife flicks out of the glove, the controller kicks, and the game's
// own melee (sound, knife animation) plays. The animation's later hit is skipped so it can't land twice.
static double NowSec() { static LARGE_INTEGER f = {}; LARGE_INTEGER c; if (!f.QuadPart) QueryPerformanceFrequency(&f); QueryPerformanceCounter(&c); return (double)c.QuadPart / (double)f.QuadPart; }
static DWORD  g_meleeTapUntil = 0;         // our alt-fire tap that starts the game's melee
static DWORD  g_meleeSuppressUntil = 0;    // skip the animation's own hit (we already struck)
struct MeleeAnim;
struct MeleeSnd { float t; const char* path; };
struct MeleeWatch {
    DWORD tapMs; void* weapon; bool bash;
    const MeleeAnim* own;      // the gun's own melee animation: its sounds (snd) let go when the game plays them
    void* snd[6];
    MeleeSnd play[6]; int nPlay;   // what RCVR plays for this strike: the wrist knife's sounds, or the gun's own for a bash
    int next, asked; bool started, hit, logged; char stAtTap[32];
};
static MeleeWatch g_mw = {};                // the last strike's swing and its sounds (see MeleeWatchUpdate)
static double g_knifeT0 = -10.0;           // wrist knife animation start
static int    g_knifeHand = 0;
static int    g_offMeleeRange = -2;
// A haptic pulse (SteamVR's vibration), on a thread of its own: now and then SteamVR's TriggerHapticPulse took 20 ms to
// come back (a hitch: two or three frames lost at 120 Hz). The game thread leaves each controller's latest pulse in a
// slot and wakes the thread, which hands it to SteamVR; the game's frame never waits. The slowest is logged
// (Motion_InputStats). Without the thread, from the game's thread as before (timed for the hitch log).
static HANDLE g_hapThread = nullptr, g_hapWake = nullptr;
static CRITICAL_SECTION g_hapCs;
struct HapSlot { bool pending; vr::TrackedDeviceIndex_t idx; unsigned short us; };
static HapSlot g_hapSlot[4];                   // (by the controller's device index, 4 at a time: the two hands' in use)
static volatile LONG g_hapSlowUs = 0, g_hapSent = 0;
static bool g_hapFailed = false;
static DWORD WINAPI HapticMain(void*)
{
    LARGE_INTEGER f; QueryPerformanceFrequency(&f);
    for (;;) {
        WaitForSingleObject(g_hapWake, INFINITE);
        for (int i = 0; i < 4; ++i) {
            EnterCriticalSection(&g_hapCs);
            HapSlot s = g_hapSlot[i];
            g_hapSlot[i].pending = false;
            LeaveCriticalSection(&g_hapCs);
            if (!s.pending) continue;
            vr::IVRSystem* sys = VR_System();
            if (!sys) continue;
            LARGE_INTEGER a, b; QueryPerformanceCounter(&a);
            sys->TriggerHapticPulse(s.idx, 0, s.us);
            QueryPerformanceCounter(&b);
            LONG took = (LONG)((b.QuadPart - a.QuadPart) * 1000000 / f.QuadPart);
            if (took > g_hapSlowUs) InterlockedExchange(&g_hapSlowUs, took);
            InterlockedIncrement(&g_hapSent);
        }
    }
}
static void HapticPulse(vr::IVRSystem* sys, vr::TrackedDeviceIndex_t idx, unsigned short us)
{
    if (!sys) return;
    if (!g_hapThread && !g_hapFailed) {
        InitializeCriticalSection(&g_hapCs);
        g_hapWake = CreateEventA(nullptr, FALSE, FALSE, nullptr);
        if (g_hapWake) g_hapThread = CreateThread(nullptr, 0, HapticMain, nullptr, 0, nullptr);
        if (!g_hapThread) { g_hapFailed = true; Log("Vibration: no thread of its own - sent from the game's thread"); }
        else { SetThreadPriority(g_hapThread, THREAD_PRIORITY_ABOVE_NORMAL); Log("Vibration: sent to SteamVR from a thread of its own"); }
    }
    if (g_hapThread) {
        bool put = false;
        EnterCriticalSection(&g_hapCs);
        int at = -1;
        for (int i = 0; i < 4; ++i) if (g_hapSlot[i].idx == idx && (g_hapSlot[i].pending || g_hapSlot[i].us)) { at = i; break; }
        if (at < 0) for (int i = 0; i < 4; ++i) if (!g_hapSlot[i].pending) { at = i; break; }
        if (at >= 0) { g_hapSlot[at].pending = true; g_hapSlot[at].idx = idx; g_hapSlot[at].us = us; put = true; }
        LeaveCriticalSection(&g_hapCs);
        if (put) { SetEvent(g_hapWake); return; }
    }
    double t0 = NowSec();
    sys->TriggerHapticPulse(idx, 0, us);
    VR_FrameTime(FT_HAPTIC, (NowSec() - t0) * 1000.0);
}
// The game thread, every 5 s or so (Motion_InputStats): the slowest pulse the vibration's thread sent, logged when slow.
static void Motion_HapticStats()
{
    LONG us = InterlockedExchange(&g_hapSlowUs, 0), n = InterlockedExchange(&g_hapSent, 0);
    static int logs = 0;
    if (n && us > 8000 && logs < 12) {
        ++logs;
        Log("Vibration: the slowest of %ld pulses took %.0f ms in SteamVR - on the vibration's own thread, so the game didn't wait "
            "for it", (long)n, us / 1000.0);
    }
}
// haptic envelopes: a short hard kick, optionally followed by an impact thud
static double g_buzzUntil[2], g_buzz2At[2], g_buzz2Len[2];
static unsigned short g_buzzUs[2], g_buzz2Us[2];
static void Buzz(int h, unsigned short us, double sec) { g_buzzUs[h] = us; g_buzzUntil[h] = NowSec() + sec; }
static void BuzzLater(int h, double delay, unsigned short us, double sec) { g_buzz2At[h] = NowSec() + delay; g_buzz2Us[h] = us; g_buzz2Len[h] = sec; }
static void BuzzAtLeast(int h, unsigned short us, double sec)     // a buzz - unless a stronger one is on
{
    if (NowSec() < g_buzzUntil[h] && g_buzzUs[h] > us) return;
    Buzz(h, us, sec);
}
// Your hand is at something it can take: strong enough to feel (0.6 ms for a frame, before v169, hardly was on a Quest),
// softer than the kick of taking it.
static void ReachTick(int h) { BuzzAtLeast(h, 2200, 0.035); }
static void ServiceBuzz()
{
    double now = NowSec();
    vr::IVRSystem* sys = VR_System();
    for (int h = 0; h < 2; ++h) {
        if (g_buzz2At[h] > 0 && now >= g_buzz2At[h]) { Buzz(h, g_buzz2Us[h], g_buzz2Len[h]); g_buzz2At[h] = 0; }
        if (now < g_buzzUntil[h] && g_cfg.haptics && sys && g_hand[h].connected) HapticPulse(sys, g_hand[h].idx, g_buzzUs[h]);
    }
}
// Knife out-ness (0..1) for the hand that struck: snaps out, holds through the strike, slides back.
static float KnifeOut(int hand)
{
    if (hand != g_knifeHand) return 0.0f;
    float t = (float)(NowSec() - g_knifeT0);
    if (t < 0.0f || t > 0.62f) return 0.0f;
    if (t < 0.055f) { float k = t / 0.055f; return k * (1.15f - 0.15f * k); }        // fast, slight overshoot
    if (t < 0.45f) return 1.0f;
    return 1.0f - (t - 0.45f) / 0.17f;
}
static float MeleeFist(int hand)
{
    if (hand != g_knifeHand) return 0.0f;
    float t = (float)(NowSec() - g_knifeT0);
    if (t < 0.0f || t > 0.75f) return 0.0f;
    if (t < 0.04f) return t / 0.04f;
    if (t < 0.55f) return 1.0f;
    return 1.0f - (t - 0.55f) / 0.2f;
}
static float MeleeRange()
{
    if (g_offMeleeRange == -2) {
        g_offMeleeRange = UE2_PropOffsetIn("Weapon", "MeleeRange");
        if (g_offMeleeRange < 0) g_offMeleeRange = UE2_PropOffset("MeleeRange");
    }
    float r = 120.0f;
    if (g_offMeleeRange > 0x28 && g_offMeleeRange < 0x2000 && g_weaponActor) {
        float v = *(float*)((uint8_t*)g_weaponActor + g_offMeleeRange);
        if (v > 20.0f && v < 1000.0f) r = v;
    }
    return r;
}
// The game's own melee hit (button melee, or an animation's hit): returns true to skip it.
static float g_gameDS = 1.0f;                // the held model's own DrawScale (the game's), seen while drawing
static bool  GunWorldHand(WeaponCfg* w, int hand, V3& Fw, V3& Rw, V3& Uw, V3& origin);
static float Reach(const WeaponCfg* w, int ax);
static bool g_ownMeleeCall = false;          // RCVR is calling the game's knife hit itself (let it through)
bool Motion_OnGameMeleeHit(void* obj)
{
    // The knife animation's hit arrives as Weapon.DoMeleeAttack (the weapon traces and damages) - and on
    // some paths as Pawn.DoMeleeAttack. Only the player's own pawn / weapon count; AI melee is left alone.
    if (g_ownMeleeCall) return false;
    if (!obj || (obj != g_viewActor && obj != g_weaponActor)) return false;
    if (g_meleeSuppressUntil && GetTickCount() < g_meleeSuppressUntil) { g_meleeSuppressUntil = 0; g_mw.hit = true; return true; }
    // a button melee: show the knife on the free hand and give it the kick
    g_knifeT0 = NowSec(); g_knifeHand = 0;
    Buzz(0, 3999, 0.05); Buzz(1, 1500, 0.03);
    return false;
}

// ---- contact: a strike lands where your knife, fist or gun actually touches an enemy's body. For a short
// moment after the swing starts, every frame checks those points against the bodies (collision cylinders)
// of the enemies near you; the first one touched takes the game's own knife hit, aimed at that spot.
struct Swing { bool active; int hand; bool bash; double t0; V3 dir; float speed; };
static Swing g_swing = {};
struct MeleeOffs { int level, ctrlList, nextCtrl, ctrlPawn, radius, height, health, shields, dmg, dmgType; bool ok; };
static MeleeOffs* MOffs()
{
    static MeleeOffs m = {}; static bool tried = false;
    if (tried) return m.ok ? &m : nullptr;
    tried = true;
    auto look = [](const char* c, const char* n) { int o = UE2_PropOffsetIn(c, n); return (o >= 0x28 && o < 0x2000) ? o : -1; };
    m.level = look("Actor", "Level"); m.ctrlList = look("LevelInfo", "ControllerList"); m.nextCtrl = look("Controller", "nextController");
    m.ctrlPawn = look("Controller", "Pawn"); m.radius = look("Actor", "CollisionRadius"); m.height = look("Actor", "CollisionHeight");
    m.health = look("Pawn", "Health"); m.shields = look("Pawn", "Shields"); m.dmg = look("Weapon", "MeleeDamage"); m.dmgType = look("Weapon", "MeleeDamageType");
    m.ok = m.level > 0 && m.ctrlList > 0 && m.nextCtrl > 0 && m.ctrlPawn > 0 && m.radius > 0 && m.height > 0 && m.health > 0;
    Log(m.ok ? "Melee: hits land where your hand touches an enemy" : "Melee: enemy list not found - strikes use the game's area hit in front of you");
    return m.ok ? &m : nullptr;
}
static float FAt(void* o, int off) { return (o && off > 0 && !IsBadReadPtr((uint8_t*)o + off, 4)) ? *(float*)((uint8_t*)o + off) : 0.0f; }
static bool IsEnemyOf(void* pawn, void* other)
{
    static void* cacheP[16]; static bool cacheR[16]; static double cacheT = 0; static int n = 0; static unsigned gen = 0;
    double now = NowSec();
    if (now - cacheT > 2.0 || gen != UE2_ObjectsGen()) { n = 0; cacheT = now; gen = UE2_ObjectsGen(); }   // relations can change (squad orders, scripts)
    for (int i = 0; i < n; ++i) if (cacheP[i] == other) return cacheR[i];
    struct { void* o; int ret; uint8_t pad[32]; } p = {}; p.o = other;
    bool r = UE2_CallFunction(pawn, "IsEnemy", &p) && p.ret != 0;
    if (n < 16) { cacheP[n] = other; cacheR[n] = r; ++n; }
    return r;
}

// ------------------------------------------------------------------ more vibration (each its own switch in the RCVR menu)
// Jumping and landing (harder the further you fell), your shots landing on an enemy (a tick in the gun hand, two for a
// kill), explosions near you (harder and longer the nearer), and footsteps (a light tap at each step, alternate hands,
// harder running). All under "Vibration" (Haptics), and scaled by "Extra vibration strength".
static double g_pawnSince = 0.0;           // when the pawn you play last changed (a level's own effects as it starts: not felt)
static unsigned short HapUs(float k)       // 0..1 -> a pulse's length (SteamVR's strength), times the strength setting
{
    float v = k * g_cfg.hapticStrength;
    if (!(v > 0.0f)) return 0;
    if (v > 1.0f) v = 1.0f;
    return (unsigned short)(250.0f + 3749.0f * v);
}
// Your shots landing: an enemy whose health or shields went down since the last frame, with you as the one that last
// hit it (Pawn.LastHitBy - the game's own record; a projectile or explosion counts as its instigator's). One gone from
// the controllers' list since (killed: its controller let go of it) with no health left counts as a kill.
struct HitSeen { void* pawn; float health, shields; };
static HitSeen g_hitSeen[64];
static int     g_nHitSeen = 0;
static void HitHaptics()
{
    MeleeOffs* m = MOffs();
    static int offBy = -2;
    if (offBy == -2) { offBy = UE2_PropOffsetIn("Pawn", "LastHitBy"); if (offBy < 0x28 || offBy > 0x2000) offBy = -1; }
    void* pc = g_lastPC;
    static unsigned gen = 0;
    if (gen != UE2_ObjectsGen()) { gen = UE2_ObjectsGen(); g_nHitSeen = 0; }   // (a level gone: its pawns with it)
    if (!m || offBy < 0 || !pc || !UE2_IsLive(pc)) { g_nHitSeen = 0; return; }
    void* me = *(void**)((uint8_t*)pc + m->ctrlPawn);
    void* level = *(void**)((uint8_t*)pc + m->level);
    if (!me || !level || !UE2_IsLive(level)) { g_nHitSeen = 0; return; }
    HitSeen now[64]; int n = 0;
    int hits = 0, kills = 0; void* hitWho = nullptr; float hitFrom = 0.0f, hitTo = 0.0f;
    auto byMe = [&](void* p) { return !IsBadReadPtr((uint8_t*)p + offBy, 4) && *(void**)((uint8_t*)p + offBy) == me; };
    void* c = *(void**)((uint8_t*)level + m->ctrlList);
    for (int guard = 0; c && guard < 256 && n < 64; ++guard) {
        if (!UE2_IsLive(c)) break;
        void* p = *(void**)((uint8_t*)c + m->ctrlPawn);
        c = *(void**)((uint8_t*)c + m->nextCtrl);
        if (!p || p == me || !UE2_IsLive(p)) continue;
        HitSeen& h = now[n++];
        h.pawn = p; h.health = FAt(p, m->health); h.shields = m->shields > 0 ? FAt(p, m->shields) : 0.0f;
        for (int i = 0; i < g_nHitSeen; ++i) {
            if (g_hitSeen[i].pawn != p) continue;
            const HitSeen& o = g_hitSeen[i];
            g_hitSeen[i].pawn = nullptr;                              // (seen: not one that's gone)
            const bool hurt = h.health < o.health - 0.01f || h.shields < o.shields - 0.01f;
            if (hurt && byMe(p) && IsEnemyOf(me, p)) {
                ++hits; hitWho = p; hitFrom = o.health; hitTo = h.health;
                if (h.health <= 0.0f && o.health > 0.0f) ++kills;
            } else if (hurt && NowSec() - g_rightShotT < 0.6) {      // (just after you fired: whose hit the game says it was)
                static int dl = 0;
                if (dl < 6) {
                    ++dl;
                    void* by = IsBadReadPtr((uint8_t*)p + offBy, 4) ? nullptr : *(void**)((uint8_t*)p + offBy);
                    char cn[64] = "?", bn[64] = "none"; UE2_ClassName(p, cn, sizeof(cn)); if (by) UE2_ClassName(by, bn, sizeof(bn));
                    Log("Vibration: %s hurt just after you fired, but the game has it last hit by %s - not felt as yours", cn, bn);
                }
            }
            break;
        }
    }
    for (int i = 0; i < g_nHitSeen; ++i) {                            // gone from the list: killed by you? (a dead pawn
        void* p = g_hitSeen[i].pawn;                                  //  may not answer IsEnemy; your squad can't die)
        if (!p || !UE2_IsLive(p) || g_hitSeen[i].health <= 0.0f) continue;
        if (FAt(p, m->health) <= 0.0f && byMe(p) && !ObjIs(p, "Commando")) { ++hits; ++kills; hitWho = p; hitFrom = g_hitSeen[i].health; hitTo = FAt(p, m->health); }
    }
    memcpy(g_hitSeen, now, sizeof(HitSeen) * (size_t)n); g_nHitSeen = n;
    if (!hits) return;
    int h1 = g_cfg.leftHanded ? 0 : 1;                                // the gun hand (and the other's pistol too)
    for (int h = 0; h < 2; ++h) {
        if (h != h1 && !DualActive()) continue;
        if (kills) { Buzz(h, HapUs(1.0f), 0.035); BuzzLater(h, 0.09, HapUs(1.0f), 0.035); }
        else Buzz(h, HapUs(0.7f), 0.022);
    }
    static int logs = 0;
    if (logs++ < 12) {
        char cn[64] = "?"; UE2_ClassName(hitWho, cn, sizeof(cn));
        Log("Vibration: your hit on %s (health %.0f -> %.0f)%s", cn, hitFrom, hitTo, kills ? " - a kill" : "");
    }
}
// Jumping, landing and footsteps: the pawn's Physics (walking 1, falling 2) and Velocity, once a frame.
static void MoveHaptics(float dt)
{
    static int offPhys = -2, offVel = -2;
    if (offPhys == -2) {
        offPhys = UE2_PropOffsetIn("Actor", "Physics");  if (offPhys < 0x28 || offPhys > 0x2000) offPhys = -1;
        offVel  = UE2_PropOffsetIn("Actor", "Velocity"); if (offVel  < 0x28 || offVel  > 0x2000) offVel  = -1;
    }
    static void* lastPawn = nullptr;
    static int lastPhys = -1; static float minVz = 0.0f; static double fallT0 = 0.0;
    static float stepDist = 0.0f; static int foot = 0;
    void* pawn = g_viewActor;
    double now = NowSec();
    if (pawn != lastPawn) { lastPawn = pawn; g_pawnSince = now; lastPhys = -1; stepDist = 0.0f; }
    if (!pawn || offPhys < 0 || offVel < 0 || !InWalkingView() || !UE2_IsLive(pawn) || IsBadReadPtr((uint8_t*)pawn + offVel, 12)) { lastPhys = -1; return; }
    const int phys = *((uint8_t*)pawn + offPhys);
    const FVector v = *(const FVector*)((uint8_t*)pawn + offVel);
    const float ws = g_cfg.worldScale > 1.0f ? g_cfg.worldScale : 95.0f;
    if (lastPhys == 1 && phys == 2) {                                 // off the ground: jumping (up), or off an edge
        fallT0 = now; minVz = v.Z;
        if (g_cfg.hapticJump && v.Z > 120.0f) { BuzzAtLeast(0, HapUs(0.35f), 0.045); BuzzAtLeast(1, HapUs(0.35f), 0.045); }
    }
    if (phys == 2 && v.Z < minVz) minVz = v.Z;
    if (lastPhys == 2 && phys == 1 && g_cfg.hapticJump) {             // landed: as hard as you came down
        const float impact = -minVz;                                  // (units a second, at the last frame in the air)
        if (impact > 220.0f && now - fallT0 > 0.15) {
            float k = (impact - 220.0f) / 700.0f; if (k > 1.0f) k = 1.0f;
            BuzzAtLeast(0, HapUs(0.3f + 0.7f * k), 0.04 + 0.10 * k); BuzzAtLeast(1, HapUs(0.3f + 0.7f * k), 0.04 + 0.10 * k);
            static int logs = 0;
            if (logs++ < 6) Log("Vibration: landed at %.1f m/s (%.0f%%)", impact / ws, 100.0f * (0.3f + 0.7f * k));
        }
    }
    lastPhys = phys;
    // footsteps: a stride's ground covered on foot (longer running), a tap in one hand then the other
    const float sp = sqrtf(v.X * v.X + v.Y * v.Y);
    if (!g_cfg.hapticFootsteps || phys != 1 || sp < 30.0f) { stepDist = 0.0f; return; }
    float run = (sp - 120.0f) / 280.0f; if (run < 0.0f) run = 0.0f; if (run > 1.0f) run = 1.0f;
    const float stride = (0.70f + 0.35f * run) * ws;
    if (stepDist == 0.0f) stepDist = 0.5f * stride;                   // (the first step half a stride after you set off)
    stepDist += sp * dt;
    if (stepDist >= stride) {
        stepDist = fmodf(stepDist, stride);
        if (stepDist == 0.0f) stepDist = 0.001f;
        foot ^= 1;
        const unsigned short us = HapUs(0.12f + 0.30f * run);         // one pulse now (unless that hand has a stronger buzz on)
        if (us && !(NowSec() < g_buzzUntil[foot] && g_buzzUs[foot] > us)) Pulse(foot, us);
    }
}
static void ExtraHaptics(float dt)
{
    if (!g_cfg.haptics || !VR_Ready()) return;
    MoveHaptics(dt);
    if (g_cfg.hapticHits && !g_scriptedNow) HitHaptics(); else g_nHitSeen = 0;
}
// An explosion's effect the game just spawned (ue2.cpp: an Emitter named ...Explo... or ...Blast...), size 1 small,
// 2 a grenade's, 3 large: felt in both hands, harder and longer the nearer it is.
void Motion_Explosion(const FVector& at, int size)
{
    if (!g_cfg.haptics || !g_cfg.hapticExplosions || !VR_Ready() || !g_haveEye || size <= 0) return;
    if (NowSec() - g_pawnSince < 3.0) return;                         // (a level's own effects as it starts)
    const float ws = g_cfg.worldScale > 1.0f ? g_cfg.worldScale : 95.0f;
    const float dx = at.X - g_bodyEye.X, dy = at.Y - g_bodyEye.Y, dz = at.Z - g_bodyEye.Z;
    const float d = sqrtf(dx * dx + dy * dy + dz * dz) / ws;          // metres
    const float range = size >= 3 ? 45.0f : size == 1 ? 10.0f : 25.0f, full = size >= 3 ? 6.0f : 2.0f;
    if (!(d < range)) return;
    float k = d <= full ? 1.0f : 1.0f - (d - full) / (range - full);
    k *= k;                                                           // (falls off quickly with distance)
    if (size == 1) k *= 0.6f;
    if (k < 0.04f) return;
    const unsigned short us = HapUs(0.25f + 0.75f * k);
    const double sec = 0.06 + 0.30 * k;
    BuzzAtLeast(0, us, sec); BuzzAtLeast(1, us, sec);
    static int logs = 0;
    if (logs++ < 10) Log("Vibration: an explosion %.1f m away (%.0f%%, %.2f s)", d, 100.0f * (0.25f + 0.75f * k), sec);
}
// The game's own knife hit (Weapon.DoMeleeAttack: a trace from your eye along your aim, MeleeRange long),
// aimed at the spot on the enemy you struck, long enough to reach it. Blood / sparks, bone damage and
// knock-back are the game's. If something got in the way of that trace, the hit is applied directly.
static bool MeleeLand(MeleeOffs* m, void* enemy, V3 at, V3 dir)
{
    void* pawn = g_viewActor; void* pc = g_lastPC; void* weap = g_weaponActor;
    int offLoc, offRot;
    if (!pawn || !pc || !weap || !UE2_ActorOffsets(offLoc, offRot)) return false;
    if (!UE2_IsLive(pawn) || !UE2_IsLive(pc) || !UE2_IsLive(weap) || !UE2_IsLive(enemy)) return false;
    float h0 = FAt(enemy, m->health), s0 = FAt(enemy, m->shields);
    V3 eye = v3(g_bodyEye.X, g_bodyEye.Y, g_bodyEye.Z);
    V3 d = sub(at, eye);
    float dist = len(d);
    FRotator* pr = (FRotator*)((uint8_t*)pc + offRot);
    FRotator save = *pr;
    pr->Yaw = Norm16(ToRot(atan2f(d.y, d.x))); pr->Pitch = Norm16(ToRot(atan2f(d.z, sqrtf(d.x * d.x + d.y * d.y)))); pr->Roll = 0;
    if (g_offMeleeRange == -2) { g_offMeleeRange = UE2_PropOffsetIn("Weapon", "MeleeRange"); if (g_offMeleeRange < 0) g_offMeleeRange = UE2_PropOffset("MeleeRange"); }
    float* range = (g_offMeleeRange > 0x28 && g_offMeleeRange < 0x2000) ? (float*)((uint8_t*)weap + g_offMeleeRange) : nullptr;
    float saveRange = range ? *range : 0.0f;
    if (range && *range < dist + 40.0f) *range = dist + 40.0f;
    struct { uint8_t pad[64]; } p = {};
    g_ownMeleeCall = true;
    bool called = UE2_CallFunction(weap, "DoMeleeAttack", &p);
    g_ownMeleeCall = false;
    if (range) *range = saveRange;
    *pr = save;
    float h1 = FAt(enemy, m->health), s1 = FAt(enemy, m->shields);
    bool landed = called && (h1 != h0 || s1 != s0);
    const char* how = "the game's knife hit";
    if (!landed && h1 > 0.0f && m->dmg > 0 && m->dmgType > 0) {
        struct { float dmg; void* inst; FVector loc; FVector mom; void* type; int bone; float ret; uint8_t pad[32]; } t = {};
        t.dmg = FAt(weap, m->dmg); if (!(t.dmg > 0.0f && t.dmg < 100000.0f)) t.dmg = 50.0f;
        t.inst = pawn; t.loc.X = at.x; t.loc.Y = at.y; t.loc.Z = at.z;
        t.mom.X = dir.x * 20000.0f; t.mom.Y = dir.y * 20000.0f; t.mom.Z = dir.z * 20000.0f;
        t.type = *(void**)((uint8_t*)weap + m->dmgType);
        landed = UE2_CallFunction(enemy, "TakeDamage", &t);
        how = "direct damage (the knife trace was blocked)";
    }
    static int logs = 0;
    if (logs++ < 40) {
        char cn[64] = "?"; UE2_ClassName(enemy, cn, sizeof(cn));
        Log("Melee: hit %s %.0f units from your eye - %s, health %.0f -> %.0f, shields %.0f -> %.0f", cn, dist, how, h0, FAt(enemy, m->health), s0, FAt(enemy, m->shields));
    }
    return landed;
}
// Points that strike: the fist and the wrist knife's tip, or the front half of the gun for a bash.
static int StrikePoints(const Swing& sw, V3* pts)
{
    int n = 0; float ws = g_cfg.worldScale;
    Hand& h = g_hand[sw.hand];
    if (!h.grip.valid || !h.aim.valid) return 0;
    if (sw.bash) {
        WeaponCfg* w = GetWeaponCfg(g_weaponName);
        V3 F, R, U, O;
        if (w->haveBox && w->mf >= 0 && w->mu >= 0 && GunWorldHand(w, sw.hand, F, R, U, O)) {
            float k = w->scale * g_gameDS, reach = Reach(w, w->mf);
            for (float t : { 0.35f, 0.7f, 1.0f }) pts[n++] = add(O, mul(F, reach * t * k));
        }
        if (n) return n;
    }
    V3 F = ToWorldDir(h.aim.F);
    V3 p = ToWorldPos(h.grip.pos);
    pts[n++] = add(p, mul(F, 0.06f * ws));                  // knuckles
    pts[n++] = add(p, mul(F, (sw.bash ? 0.12f : 0.20f) * ws)); // knife tip (or the gun's front, roughly)
    pts[n++] = p;
    return n;
}
static void UpdateSwing()
{
    if (!g_swing.active) return;
    double age = NowSec() - g_swing.t0;
    MeleeOffs* m = MOffs();
    void* pawn = g_viewActor;
    if (!m || !pawn || age > 0.30 || g_scriptedNow) {
        if (g_swing.active && age > 0.30) { static int logs = 0; if (logs++ < 20) Log("Melee: %s touched nothing", g_swing.bash ? "gun bash" : "strike"); }
        g_swing.active = false; return;
    }
    V3 pts[6]; int np = StrikePoints(g_swing, pts);
    if (!np) return;
    if (Scav_Struck(g_swing.hand, pts, np, g_swing.dir)) {     // the droid in your other hand: stabbed (next game tick)
        g_swing.active = false;
        Buzz(g_swing.hand, 3999, 0.08); Buzz(g_swing.hand ^ 1, 3999, 0.06);
        return;
    }
    void* level = *(void**)((uint8_t*)pawn + m->level);
    if (!level || IsBadReadPtr((uint8_t*)level + m->ctrlList, 4)) return;
    int offLoc, offRot; UE2_ActorOffsets(offLoc, offRot);
    float margin = g_cfg.meleeAssist ? 22.0f : 10.0f;       // how close counts as touching (Unreal units)
    void* best = nullptr; V3 bestAt = v3(0, 0, 0); float bestD = 1e9f;
    void* c = *(void**)((uint8_t*)level + m->ctrlList);
    for (int guard = 0; c && guard < 512; ++guard) {
        if (IsBadReadPtr(c, m->nextCtrl + 4)) break;
        void* e = *(void**)((uint8_t*)c + m->ctrlPawn);
        c = *(void**)((uint8_t*)c + m->nextCtrl);
        if (!e || e == pawn || IsBadReadPtr(e, 0x300)) continue;
        if (FAt(e, m->health) <= 0.0f) continue;
        FVector el = *(FVector*)((uint8_t*)e + offLoc);
        float r = FAt(e, m->radius) + margin, hh = FAt(e, m->height) + margin;
        for (int i = 0; i < np; ++i) {
            float dx = pts[i].x - el.X, dy = pts[i].y - el.Y, dz = pts[i].z - el.Z;
            float dxy = sqrtf(dx * dx + dy * dy);
            if (dxy > r || fabsf(dz) > hh) continue;
            if (dxy < bestD && IsEnemyOf(pawn, e)) {
                bestD = dxy; best = e;
                float hz = FAt(e, m->height) * 0.8f;          // the spot struck: on the body, at that height
                bestAt = v3(el.X, el.Y, el.Z + (dz > hz ? hz : dz < -hz ? -hz : dz));
            }
            break;
        }
    }
    if (!best) return;
    g_swing.active = false;
    MeleeLand(m, best, bestAt, g_swing.dir);
    // the thud as it connects
    Buzz(g_swing.hand, 3999, g_swing.bash ? 0.09 : 0.08);
    if (g_swing.bash) Buzz(g_swing.hand ^ 1, 3999, 0.06);
}
// ---- the swing's sound. Each strike starts the game's own melee (the alt-fire tap above): the weapon goes into its
// 'Melee' state and plays its first-person MeleeAttack animation, whose notifies play the swing sounds and make the
// hit (which RCVR skips - it struck already). Those sounds didn't always come: not when the weapon was in a state
// that ignores alt-fire (being drawn), and - reported after the heavy repeater was taken - not at all for a while,
// with the game's swing running. So the swing's sounds are RCVR's, played for your body the way the game plays its
// first-person foley, and the animation's own copies of them are let go (ue2.cpp's CheckHearSound hook asks
// Motion_MeleeSoundFilter), so each is heard once. Which sounds goes by what struck, not by the gun in your hand:
//   - the wrist knife (a strike of your free hand): the vibroblade's own - out of the gauntlet, its shing, back in -
//     whatever the gun (the gun's own melee may be a butt-stroke: the shotgun's, the Trandoshan rifle's);
//   - the gun (a bash with your gun hand): that gun's own melee sounds (its MeleeAttack animation's notifies, read from
//     hudarms.ukx, at their times in it); for a gun whose own melee is the knife (the DC-17's, the SMG's), the knife's
//     part of them is left out and the rest played from the moment you strike.
// The log says what the game did.
struct MeleeAnim { const char* gun; float hit; bool blade; MeleeSnd s[6]; };   // blade: the gun's own melee is the wrist knife
static const MeleeAnim kMeleeAnims[] = {      // gun: part of the third-person model's name ('3P.<gun>Attachment')
    { "DC17mBlaster",    0.29f, true,  { { 0.24f, "GEN_Sound.Foley_Movement.fol_GEN_dc17MeleeSeq_01" }, { 0.32f, "GEN_Sound.Weapons.blade_shings" },
                                         { 0.63f, "GEN_Sound.Foley_Movement.fol_GEN_dc17MeleeSeq_02" }, { 1.06f, "GEN_Sound.Foley_Movement.fol_GEN_dc17MeleeSeq_03" } } },
    { "DC17mSniper",     0.29f, true,  { { 0.00f, "GEN_Sound.Foley_Movement.fol_GEN_dc17Melee_01" }, { 0.29f, "GEN_Sound.Weapons.blade_shings" } } },
    { "DC17mAntiArmor",  0.33f, true,  { { 0.00f, "GEN_Sound.Foley_Movement.fol_GEN_wepGrab_02" }, { 0.28f, "GEN_Sound.Foley_Movement.fol_GEN_melBlade_st_01" },
                                         { 0.34f, "GEN_Sound.Weapons.blade_shings" }, { 0.60f, "GEN_Sound.Foley_Movement.fol_GEN_melBlade_nd_01" },
                                         { 0.83f, "GEN_Sound.Foley_Movement.fol_GEN_wepGrab_01" } } },
    { "DC15",            0.20f, false, { { 0.00f, "GEN_Sound.Foley_Movement.fol_GEN_dc15_melee_01" } } },
    { "TrandoshanRifle", 0.56f, false, { { 0.00f, "GEN_Sound.Foley_Movement.fol_GEN_TransRifleMelee_01" }, { 0.50f, "GEN_Sound.Foley_Movement.fol_GEN_TransRifleMelee_02" } } },
    { "SMG",             0.30f, true,  { { 0.13f, "GEN_Sound.Foley_Movement.fol_GEN_dc15_melee_01" }, { 0.24f, "GEN_Sound.Foley_Movement.fol_GEN_melBlade_st_01" },
                                         { 0.26f, "GEN_Sound.Weapons.blade_shings" }, { 0.60f, "GEN_Sound.Foley_Movement.fol_GEN_melBlade_nd_01" } } },
    { "Shotgun",         0.16f, false, { { 0.00f, "GEN_Sound.Foley_Movement.fol_GEN_shotgunMeleeSeq_01" }, { 0.01f, "GEN_Sound.Foley_Movement.fol_GEN_shotgunMeleeSeq_02" } } },
    { "RocketLauncher",  0.39f, false, { { 0.01f, "GEN_Sound.Foley_Movement.fol_GEN_rocketGrndSeq_01" }, { 0.20f, "GEN_Sound.Foley_Movement.fol_GEN_dc15_melee_01" },
                                         { 0.37f, "GEN_Sound.Foley_Movement.fol_GEN_rocketEquipSeq_02" }, { 0.57f, "GEN_Sound.Foley_Movement.fol_GEN_rocketEquipSeq_01" } } },
    { "EliteBeam",       0.23f, false, { { 0.13f, "GEN_Sound.Foley_Movement.fol_GEN_shotgunUnload_01" }, { 0.40f, "GEN_Sound.Creatures.cre_elBeam_01" } } },
    { "ConcussionRifle", 0.30f, false, { { 0.00f, "GEN_Sound.Foley_Movement.fol_GEN_concRflMelee_01" }, { 0.41f, "GEN_Sound.Foley_Movement.fol_GEN_concRflMelee_02" } } },
    { "Bowcaster",       0.27f, false, { { 0.00f, "GEN_Sound.Foley_Movement.fol_GEN_bowcastMelee" } } },
};
// The wrist knife's own (the vibroblade's sounds in the knife guns' melee animations: melBlade_st as it comes out of the
// gauntlet, blade_shings as it cuts, melBlade_nd as it goes back) - at the times RCVR's knife does them: out at the
// strike, back in 0.45 s later.
static const MeleeSnd kKnifeSnd[] = {
    { 0.00f, "GEN_Sound.Foley_Movement.fol_GEN_melBlade_st_01" },
    { 0.04f, "GEN_Sound.Weapons.blade_shings" },
    { 0.43f, "GEN_Sound.Foley_Movement.fol_GEN_melBlade_nd_01" },
};
static const MeleeAnim* MeleeAnimFor(const char* name)
{
    for (const MeleeAnim& m : kMeleeAnims) if (name && strstr(name, m.gun)) return &m;
    return &kMeleeAnims[3];                          // anything else: the DC-15s's (a plain swing)
}
static bool StateIsMelee(const char* st)
{
    for (const char* s = st; s && *s; ++s) if ((s[0] == 'M' || s[0] == 'm') && _strnicmp(s, "melee", 5) == 0) return true;
    return false;
}
static const DWORD kMeleeSndWindow = 1600;           // ms after a strike: its animation's sounds are RCVR's
static void MeleeWatchStart(bool bash)
{
    MeleeWatch& w = g_mw;
    w.tapMs = GetTickCount(); w.weapon = g_weaponActor; w.own = MeleeAnimFor(g_weaponName); w.bash = bash;
    w.next = 0; w.asked = 0; w.started = w.hit = w.logged = false;
    for (int i = 0; i < 6; ++i) w.snd[i] = w.own->s[i].path ? UE2_FindSound(w.own->s[i].path) : nullptr;   // (the game's: let go)
    w.nPlay = 0;
    if (!bash) {                                       // the wrist knife: its own sounds, whatever the gun
        for (const MeleeSnd& k : kKnifeSnd) w.play[w.nPlay++] = k;
    } else {                                           // the gun: its own swing's, without the knife's part
        float t0 = -1.0f;
        for (int i = 0; i < 6 && w.own->s[i].path; ++i) {
            const char* p = w.own->s[i].path;
            if (w.own->blade && (strstr(p, "blade_shings") || strstr(p, "melBlade"))) continue;
            if (t0 < 0.0f) t0 = w.own->blade ? w.own->s[i].t : 0.0f;   // (a knife gun's: from the moment you strike)
            w.play[w.nPlay].t = w.own->s[i].t - t0; w.play[w.nPlay].path = p; ++w.nPlay;
        }
        if (!w.nPlay) w.play[w.nPlay++] = kMeleeAnims[3].s[0];         // (nothing but the knife's: a plain swing)
    }
    const char* st = UE2_StateName(g_weaponActor);
    snprintf(w.stAtTap, sizeof(w.stAtTap), "%s", st ? st : "?");
    if (StateIsMelee(st)) w.started = true;
}
// ue2.cpp, for every sound the game plays through its audio's CheckHearSound (animation notifies among them):
// true = don't play it - it is one of the swing's sounds RCVR is playing for this strike.
static bool Sg_DropGameSound(void* actor, void* sound);
static bool Sg_PumpHeld();                           // the free hand has the shotgun's pump (not a punch)
static bool Reload_GunOpen();                        // the gun in your hand is open for reloading (its free hand isn't punching)
bool Motion_MeleeSoundFilter(void* actor, void* sound)
{
    if (Sg_DropGameSound(actor, sound)) return true;     // (the shotgun's own pumping after a shot: you pump it yourself)
    const MeleeWatch& w = g_mw;
    if (!w.tapMs || !sound || GetTickCount() - w.tapMs > kMeleeSndWindow) return false;
    if (actor != w.weapon && actor != g_viewActor) return false;
    for (int i = 0; i < 6; ++i) if (w.snd[i] && w.snd[i] == sound) { ++g_mw.asked; return true; }
    return false;
}
static void MeleeWatchUpdate()
{
    MeleeWatch& w = g_mw;
    if (!w.tapMs) return;
    DWORD now = GetTickCount(), age = now - w.tapMs;
    if (!w.started && w.weapon && UE2_IsLive(w.weapon) && StateIsMelee(UE2_StateName(w.weapon))) w.started = true;
    void* who = g_viewActor ? g_viewActor : w.weapon;    // your body: heard at once, full volume, like the game's own foley
    float t = (float)age / 1000.0f;
    while (who && w.next < w.nPlay && w.play[w.next].t <= t) {
        UE2_PlaySound(who, w.play[w.next].path, false);
        ++w.next;
    }
    if (age > kMeleeSndWindow) {
        static int logs = 0;
        if (!w.logged && logs++ < 10)
            Log("Melee: %s sounds played by RCVR (%d, with '%s' in your hand); the game's own swing %s (weapon state '%s' at the "
                "strike), its animation asked for %d of its sounds (let go) and %s its hit%s", w.bash ? "the gun bash's - the gun's own -" :
                "the wrist knife's", w.next, g_weaponName, w.started ? "ran" : "didn't start", w.stAtTap, w.asked,
                w.hit ? "made" : "didn't make", w.started && !w.asked ? " - its sounds were never asked for" : "");
        w.logged = true; w.tapMs = 0;
    }
}
static void DoStrike(int hand, bool gunBash, V3 dirT, float speed)
{
    void* pawn = g_viewActor; void* pc = g_lastPC;
    bool weaponFresh = g_weaponActor && GetTickCount() - g_weaponSeenMs < 1500;
    int offLoc, offRot;
    if (!pawn || !pc || !weaponFresh || !UE2_ActorOffsets(offLoc, offRot)) return;
    V3 dw = ToWorldDir(dirT);
    g_meleeSuppressUntil = GetTickCount() + 1400;     // the game's melee animation hit is decided by contact instead
    g_meleeTapUntil = GetTickCount() + 70;            // start the game's melee: swing sound, knife animation
    MeleeWatchStart(gunBash);                         // ...and make sure it's heard: the knife's sounds, or the gun's
    if (!gunBash) { g_knifeT0 = NowSec(); g_knifeHand = hand; }
    Buzz(hand, 3999, gunBash ? 0.045 : 0.03);         // the kick as the swing starts; the thud comes on contact
    if (gunBash) Buzz(hand ^ 1, 2200, 0.03);
    if (!MOffs()) {                                    // no enemy list: the game's area hit in front of you, as before
        UE2_DoMeleeAttack(pawn, Norm16(ToRot(atan2f(dw.y, dw.x))));
        return;
    }
    g_swing.active = true; g_swing.hand = hand; g_swing.bash = gunBash; g_swing.t0 = NowSec(); g_swing.dir = dw; g_swing.speed = speed;
    static int logs = 0;
    if (logs++ < 30) Log("Melee: %s %s at %.1f m/s", hand ? "right" : "left", gunBash ? "gun bash" : "knife strike", speed);
    UpdateSwing();                                     // already touching?
}
static void UpdateMelee()
{
    ServiceBuzz();
    UpdateSwing();
    MeleeWatchUpdate();
    static DWORD lastGrenade = 0;
    if (eLTrig.down) lastGrenade = GetTickCount();
    if (!g_cfg.physicalMelee || !Motion_Active() || VR_InScreenMode() || g_calib || g_scriptedNow || Menu_IsOpen()) return;
    if (g_ctrlState[0] && !strstr(g_ctrlState, "Walking")) return;          // on a turret, using a panel, healing...
    vr::TrackedDevicePose_t hp = VR_Poses()[vr::k_unTrackedDeviceIndex_Hmd];
    if (!hp.bPoseIsValid) return;
    Pose H = ToPose(hp.mDeviceToAbsoluteTracking);
    V3 chest = v3(H.pos.x, H.pos.y, H.pos.z - 0.28f);
    V3 fwd = H.F; fwd.z = 0; fwd = norm(fwd);
    static bool armed[2] = { true, true };
    static double calm[2] = { 0, 0 }, lastStrike = -10.0;
    double now = NowSec();
    for (int i = 0; i < 2; ++i) {
        Hand& h = g_hand[i];
        if (!h.grip.valid || !h.velValid) continue;
        bool gunHand = i == 1 ? Holster_GunOut() : DualActive();   // with two pistols both hands bash with the gun
        V3 v = h.vel; float sp = len(v);
        // re-arm once the hand has settled (so one swing = one strike, however long the follow-through)
        V3 rel = sub(h.grip.pos, chest), out = norm(rel);
        float outward = dot(v, out);
        if (sp < 1.0f) { if (calm[i] == 0) calm[i] = now; if (now - calm[i] > 0.06) armed[i] = true; } else calm[i] = 0;
        if (outward < -0.4f) armed[i] = true;                                  // pulling back for the next one (jab-jab)
        if (gunHand && !g_cfg.meleeGunBash) continue;
        if (i == 0 && !gunHand && (g_twoHanded || Sg_PumpHeld() || Reload_GunOpen())) { armed[i] = false; continue; }   // this hand
                                                                                                                       // is holding the
                                                                                                                       // gun, or loading it
        if (i == 0 && !gunHand && Reload_HandBusy()) { armed[i] = false; continue; }    // slamming a power cell home is not a punch
        if (Holster_HandBusy(i)) { armed[i] = false; continue; }                       // reaching for a gun on your body
        if (Scav_HandBusy(i)) { armed[i] = false; continue; }                          // holding a droid (throwing it isn't a punch)
        if (i == 0 && Sign_HandBusy()) { armed[i] = false; continue; }                 // signing a squad order isn't a punch
        if (i == 0 && BlHandle_Busy()) { armed[i] = false; continue; }                 // racking the DC-17m charging handle isn't a punch
        if (i == 1 && Revive_Holding()) { armed[i] = false; continue; }                // holding the revive tool isn't a punch
        if (!armed[i] || now - lastStrike < 0.5) continue;
        float thr = g_cfg.meleeSpeed * (gunHand ? 1.35f : 1.0f);
        if (sp < thr) continue;
        if (outward < 0.35f * sp) continue;                                    // moving away from you: a strike, not a pull back
        if (dot(rel, fwd) < -0.05f) continue;                                  // not behind you
        if (!gunHand) {
            if (GetTickCount() - lastGrenade < 700) continue;                  // that was a grenade throw
            if (g_cfg.meleeNeedsFist && h.st.rAxis[2].x < 0.5f) continue;
        }
        V3 d = add(mul(norm(v), 0.6f), mul(out, 0.4f)); d.z = 0;
        if (len(d) < 0.2f) d = fwd;                                            // straight down/up: strike ahead
        armed[i] = false; lastStrike = now;
        DoStrike(i, gunHand, norm(d), sp);
    }
}

// Once per engine frame, from the Draw hook: read controllers and feed buttons to the game.
// ---- body calibration (T-pose; RCVR menu, HANDS). Stand up straight with your arms straight out to your sides and hold
// still: measured over a second are the span between your wrists (the full body is sized so its arms are as long as
// yours) and your eyes' height above your room's floor (you then see from your own height - RealHeight - and crouching
// for real goes by it). Kept in rcvr.ini (BodyCalSpan, BodyCalEye).
struct BodyCal {
    bool on; int phase; double t0, holdT0, nextTick, doneT; int n; double sSpan, sEye; int nEye;
    V3 rA, rB, rH; char line[4][160];
};
static void GetHandsNow(HandFrame out[2], bool force);
static BodyCal g_bcal = {};
enum { BC_WAIT = 1, BC_HOLD = 2, BC_DONE = 3 };
bool Motion_BodyCalActive() { return g_bcal.on; }
void Motion_BodyCalStart()
{
    if (g_bcal.on && g_bcal.phase == BC_DONE && NowSec() - g_bcal.doneT < 1.5) return;   // (a squeeze as you lower your arms)
    g_bcal = BodyCal(); g_bcal.on = true; g_bcal.phase = BC_WAIT; g_bcal.t0 = NowSec();
    snprintf(g_bcal.line[0], 160, "Stand up straight. Hold your arms straight out to your sides, like a T.");
    Log("Body calibration: started - waiting for a T-pose");
}
void Motion_BodyCalStop() { if (g_bcal.on) Log("Body calibration: closed"); g_bcal.on = false; }
int Motion_BodyCalStatus(char lines[4][160])
{
    for (int i = 0; i < 4; ++i) memcpy(lines[i], g_bcal.line[i], 160);
    return g_bcal.on ? g_bcal.phase : 0;
}
static bool CalibDowned()                           // (down and waiting for a revive, as the buttons have it further on)
{
    for (const char* s = g_ctrlState; *s; ++s) if (_strnicmp(s, "incapac", 7) == 0) return true;
    return false;
}
static void BodyCal_Update()
{
    if (!g_bcal.on || g_bcal.phase == BC_DONE) return;
    char (*L)[160] = g_bcal.line;
    double now = NowSec();
    const vr::TrackedDevicePose_t& hp = VR_Poses()[vr::k_unTrackedDeviceIndex_Hmd];
    HandFrame hf[2]; GetHandsNow(hf, true);                         // (not the frame's cached hands: built before the camera)
    float wa[3], wb[3], f3[3], b3[3];
    bool wrists = hf[0].valid && hf[1].valid && Hands_WristPose(hf[0], wa, f3, b3, true) && Hands_WristPose(hf[1], wb, f3, b3, true);
    if (!hp.bPoseIsValid || !g_hand[0].grip.valid || !g_hand[1].grip.valid || !wrists) {
        snprintf(L[1], 160, VR_InScreenMode() || !Motion_Active() ? "Calibrate in a mission, not in the game's menus." : "Your headset and both controllers need to be tracked.");
        L[2][0] = 0; g_bcal.phase = BC_WAIT; return;
    }
    Pose H = ToPose(hp.mDeviceToAbsoluteTracking);
    V3 a = g_hand[0].grip.pos, b = g_hand[1].grip.pos;            // (metres, your recentred room frame)
    float ws = g_cfg.worldScale > 1.0f ? g_cfg.worldScale : 95.0f;
    float span = sqrtf((wa[0] - wb[0]) * (wa[0] - wb[0]) + (wa[1] - wb[1]) * (wa[1] - wb[1]) + (wa[2] - wb[2]) * (wa[2] - wb[2])) / ws;
    float eye = VR_HeadAbsHeight();
    // is it a T? hands level with each other, a little below your eyes, wide apart, your head between them
    V3 d = sub(b, a);
    float dl = sqrtf(d.x * d.x + d.y * d.y);
    float mid = dl > 0.1f ? ((H.pos.x - a.x) * d.x + (H.pos.y - a.y) * d.y) / (dl * dl) : -1.0f;
    V3 nk = H.pos;                                                  // (the base of your neck: ~9 cm behind your eyes)
    { float fx = H.F.x, fy = H.F.y, fl = sqrtf(fx * fx + fy * fy); if (fl > 0.2f) { nk.x -= 0.09f * fx / fl; nk.y -= 0.09f * fy / fl; } }
    float da = H.pos.z - a.z, db = H.pos.z - b.z;                   // (how far below your eyes)
    float off = dl > 0.1f ? fabsf((nk.x - a.x) * d.y - (nk.y - a.y) * d.x) / dl : 1.0f;     // (your neck off the line between your hands)
    const char* fix = nullptr;
    if (span < 0.9f || len(d) < 0.8f) fix = "Spread your arms wider - straight out to the sides.";
    else if (mid < 0.3f || mid > 0.7f) fix = "Stand between your hands, arms out to both sides.";
    else if (off > 0.18f) fix = "Arms straight out to your sides, not in front of you.";
    else if (fabsf(a.z - b.z) > 0.12f) fix = "Keep both hands at the same height.";
    else if (da < 0.07f || db < 0.07f) fix = "Lower your hands to shoulder height.";          // (shoulders: ~19 cm below your eyes)
    else if (da > 0.31f || db > 0.31f) fix = "Raise your hands to shoulder height.";
    else if (eye > 0.0f && eye < 1.05f * span) fix = "Stand up straight - this is measured standing.";   // (sitting: eyes too low for those arms)
    snprintf(L[2], 160, "Now: wrists %.2f m apart, hands %.0f cm below your eyes%s", span, 50.0f * (da + db),
             eye > 0.0f ? "" : "  (SteamVR has no floor height: only your arms are measured)");
    if (eye > 0.0f) { size_t n = strlen(L[2]); snprintf(L[2] + n, 160 - n, ", eyes %.2f m above the floor", eye); }
    if (fix) {
        static int lost = 0;
        if (g_bcal.phase == BC_HOLD && lost++ < 10) Log("Body calibration: lost the T (%s)", fix);
        g_bcal.phase = BC_WAIT;
        snprintf(L[1], 160, "%s", fix);
        if (now >= g_bcal.nextTick) { g_bcal.nextTick = now + 0.7; Pulse(0, 250); Pulse(1, 250); }
        return;
    }
    if (g_bcal.phase == BC_WAIT) {                                  // a T: hold it still
        g_bcal.phase = BC_HOLD; g_bcal.holdT0 = now; g_bcal.n = 0; g_bcal.sSpan = g_bcal.sEye = 0.0; g_bcal.nEye = 0;
        g_bcal.rA = a; g_bcal.rB = b; g_bcal.rH = H.pos;
    }
    if (len(sub(a, g_bcal.rA)) > 0.04f || len(sub(b, g_bcal.rB)) > 0.04f || len(sub(H.pos, g_bcal.rH)) > 0.04f) {
        g_bcal.holdT0 = now; g_bcal.n = 0; g_bcal.sSpan = g_bcal.sEye = 0.0; g_bcal.nEye = 0;   // moved: start the second again
        g_bcal.rA = a; g_bcal.rB = b; g_bcal.rH = H.pos;
    }
    g_bcal.sSpan += span; ++g_bcal.n;
    if (eye > 0.0f) { g_bcal.sEye += eye; ++g_bcal.nEye; }
    double held = now - g_bcal.holdT0;
    snprintf(L[1], 160, "Got your T - hold still...  %.0f", ceil(1.2 - held > 0.0 ? 1.2 - held : 0.0));
    if (now >= g_bcal.nextTick) { g_bcal.nextTick = now + 0.25; Pulse(0, 600); Pulse(1, 600); }
    if (held < 1.2 || g_bcal.n < 20) return;
    // done
    float sp = (float)(g_bcal.sSpan / g_bcal.n);
    float ey = g_bcal.nEye > g_bcal.n / 2 ? (float)(g_bcal.sEye / g_bcal.nEye) : 0.0f;
    if (!(ey >= 1.0f && ey <= 2.3f)) ey = 0.0f;
    g_cfg.bodyCalSpan = sp;
    if (ey > 0.0f || g_cfg.bodyCalEye <= 0.0f) g_cfg.bodyCalEye = ey;
    char buf[32];
    snprintf(buf, sizeof(buf), "%.3f", g_cfg.bodyCalSpan); WritePrivateProfileStringA("VR", "BodyCalSpan", buf, g_iniPath);
    snprintf(buf, sizeof(buf), "%.3f", g_cfg.bodyCalEye);  WritePrivateProfileStringA("VR", "BodyCalEye", buf, g_iniPath);
    g_bcal.phase = BC_DONE; g_bcal.doneT = now;
    Pulse(0, 3500); Pulse(1, 3500);
    snprintf(L[0], 160, "Done - the body is your size now.");
    if (ey > 0.0f) snprintf(L[1], 160, "Your wrists span %.2f m, and your eyes are %.2f m above the floor.", sp, ey);
    else snprintf(L[1], 160, "Your wrists span %.2f m. (No floor height from SteamVR: you keep the game's eye height.)", sp);
    snprintf(L[2], 160, ey > 0.0f && g_cfg.realHeight ? "You now see from your own height, and crouch for real from it." :
                        ey > 0.0f ? "Turn on 'See from my real height' to see from your own height." : "");
    Log("Body calibration: T-pose held - wrists %.3f m apart, eyes %.3f m above the floor (saved: BodyCalSpan, BodyCalEye)", sp, ey);
}

// ---- the laser pointer for menus (laser.cpp): the RCVR menu open, or the game's menus on the virtual screen
static unsigned g_menuKeys = 0;                      // the stick's presses on the game's menus (Motion_MenuKeysSent)
static int LaserPump()
{
    int target = Menu_IsOpen() ? LASER_MENU : VR_InScreenMode() ? LASER_SCREEN : LASER_OFF;
    LaserHand lh[2];
    const Edge* trig[2] = { &eLTrig, &eRTrig };
    for (int i = 0; i < 2; ++i) {
        const Hand& h = g_hand[i];
        LaserHand& l = lh[i];
        memset(&l, 0, sizeof(l));
        l.ok = h.connected && h.laserOk;
        l.hand = i; l.dev = h.idx;
        memcpy(l.local, h.laserLocal.m, sizeof(l.local));
        memcpy(l.world, h.laserWorld.m, sizeof(l.world));
        l.down = trig[i]->down; l.pressed = trig[i]->pressed; l.released = trig[i]->released;
    }
    return Laser_Frame(target, lh, 1);
}
void Motion_MenuClick(bool down) { HoldKey(IK_LeftMouse, down); }     // (only into the game's own window: HoldKey)
unsigned Motion_MenuKeysSent() { return g_menuKeys; }
void Motion_LaserTick(int hand, unsigned short us) { if (hand == 0 || hand == 1) Pulse(hand, us); }

// ---- squad orders by hand signal (HandSignals, off by default). The free hand's Y button (the left one, right-handed):
//   hold Y, sign with that hand, let go of Y -
//     two pushes forward, palm first ............ Search & Destroy (the game's F1)
//     the hand up by your face, then brought down  Form Up (F2)
//     a level circle, like a lasso .............. Recall (F4)
//   Y tapped twice: Secure Position (F3), where your gun points as you tap the second time (it needs aiming).
//   Hold Y and press B: the pause menu (Y alone no longer pauses; B first would have reloaded).
// While Y is held for a sign, that hand's grip and trigger and the B button do nothing else - no grenade, no power
// cell, no reload, no punch - and each stays that way until it is let go. With that hand busy (a grenade, a cell, a
// module, the gun braced, the second pistol) Y still double-taps and pauses, but doesn't sign.
// Every sign - or what it lacked - goes into rcvr.log as "Hand signal: ...": the Sign* settings tune it.
static bool  HeadPose(Pose& H);                        // (with the holsters, further down)
enum { SG_IDLE = 0, SG_SIGN, SG_HELD, SG_POINT };     // Y up / held and signing / held for something else / pointing
static const int kSignMax = 720;                      // (4 s at 180 frames a second)
static SignSample g_sgS[kSignMax];                    // the hand while Y is held (handsign.h)
static int    g_sgN = 0, g_sgState = SG_IDLE;
static double g_sgT0 = 0.0, g_sgTapUp = -10.0, g_sgBusyUntil = 0.0;
static bool   g_sgUsed = false;                       // this press of Y went to something else (B, a second tap)
static V3     g_sgF = { 1, 0, 0 }, g_sgR = { 0, 1, 0 };   // your facing (level) as Y went down
static float  g_sgPath = 0.0f;                        // how far the hand has gone since Y went down (metres)...
static float  g_sgOff = 0.0f;                         // ...and the furthest it has been from where it was then
static bool   g_sgMaskGrip = false, g_sgMaskTrig = false, g_sgMaskB = false;
static Edge   g_sgB, g_sgGrip;                        // raw B and free-hand grip (before masking)
static bool     g_sgPointLocked = false;
static double   g_sgPointLastLockAt = -10.0;
static double   g_sgPointLastTickBuzz = -10.0;
static FRotator g_sgPointLastRot = {};
static uint8_t  g_sgPointLastTT = 0;
static double   g_sgPointHoldRotUntil = -10.0;
static bool     g_sgStopUsePending = false;
static int    g_sgOrder = -1;                         // this frame: an order to give (0..3 = the game's F1..F4)...
static bool   g_sgPause = false;                      // ...or the pause menu
static const char* const kSignOrder[4] = { "Search & Destroy", "Form Up", "Secure Position", "Recall" };

static int    g_sgId = 0;                             // signs made this run (rcvr_signs.csv, rcvr.log "Hand signal #n")
const char* RCVR_Dir();                               // (main.cpp: the game's System folder)

static bool Sign_HandBusy() { return g_sgState == SG_SIGN || g_sgState == SG_POINT || NowSec() < g_sgBusyUntil; }
static bool Sign_PointActive() { return g_sgState == SG_POINT; }
// Each sign's hand path, for tuning (SignDump): rcvr_signs.csv next to rcvr.log, a new file each run. One line a frame:
// the sign's number, what it came to (0 / 1 / 3 = F1 / F2 / F4, -1 none), then the sample (handsign.h).
static void SignDump(int id, int result)
{
    if (!g_cfg.signDump || g_sgN <= 0) return;
    static bool fresh = true;
    char path[MAX_PATH];
    snprintf(path, sizeof(path), "%srcvr_signs.csv", RCVR_Dir());
    FILE* f = fopen(path, fresh ? "w" : "a");
    if (!f) return;
    if (fresh) { fprintf(f, "sign,result,t,px,py,pz,vx,vy,vz\n"); fresh = false; }
    for (int i = 0; i < g_sgN; ++i) {
        const SignSample& s = g_sgS[i];
        fprintf(f, "%d,%d,%.4f,%.4f,%.4f,%.4f,%.3f,%.3f,%.3f\n", id, result, s.t, s.p.x, s.p.y, s.p.z, s.v.x, s.v.y, s.v.z);
    }
    fclose(f);
}
// ---- orders that keep your gun (OrderKeepsGun). The game's F1-F4 exec functions (CTPlayer) give the order, then switch
// to the HandSignal "weapon" for the arm animation (SwitchWeapon(11)): the gun is put away for a second and a half, and
// the first time that animation is loaded the game stalls half a second. Use on a squad marker (CTPlayer.Use ->
// ExecuteMarker -> StartHandSignal) does the same. In VR the animation isn't drawn (ActionAnimations), so the gun just
// vanishes - RCVR calls the exec function itself instead, with PlayerController.bOkToSwitchWeapon off for the call
// (Engine's exec SwitchWeapon returns at once then), and puts that back as it was: what the function does happens, the
// hand-signal weapon switch it ends with doesn't. False if it can't be done (the caller presses the key instead).
static bool CallKeepingGun(const char* fn)
{
    static int off = -2;
    static uint32_t mask = 0;
    void* pc = g_lastPC;
    if (!pc || !UE2_IsLive(pc)) return false;
    if (off == -2) {
        int o2 = -1; uint32_t m = 0;
        if (UE2_BoolProp("PlayerController", "bOkToSwitchWeapon", o2, m) && o2 > 0 && m) {
            off = o2; mask = m;
            Log("Orders: PlayerController.bOkToSwitchWeapon at +0x%X (bit %08X) - squad orders keep your gun in your hand", off, mask);
        } else {
            off = -1;
            Log("Orders: PlayerController.bOkToSwitchWeapon not found - orders press their keys (the gun goes away for the game's hand signal)");
        }
    }
    if (off < 0 || IsBadWritePtr((uint8_t*)pc + off, 4)) return false;
    uint32_t* w = (uint32_t*)((uint8_t*)pc + off);
    const uint32_t was = *w & mask;
    *w &= ~mask;
    uint8_t parms[16] = {};
    const bool ok = UE2_CallFunction(pc, fn, parms);
    *w = (*w & ~mask) | was;
    static int logs = 0;
    if (logs++ < 10 || !ok) Log("Orders: %s %s", fn, ok ? "called directly - no hand-signal animation, the gun stays" : "not found - its key is pressed instead");
    return ok;
}
// (Not with "Action animations" on: whoever turned those on wants to see the game's arms give the order.)
static bool OrdersKeepGun() { return g_cfg.orderKeepsGun && !g_cfg.actionAnims; }
static bool OrderKeepingGun(int o)
{
    static const char* const kFn[4] = { "SetStanceOffensive", "SetStanceDefensive", "SquadEngage", "CancelAllMarkers" };
    return o >= 0 && o <= 3 && CallKeepingGun(kFn[o]);
}
static bool SignHandFree()
{
    return g_hand[0].grip.valid && !g_twoHanded && !g_lHold && !DualActive() && !Reload_HandBusy() && !Reload_HoldsCell() &&
           !Module_Busy() && !Grenade_Busy(0) && !Scav_HandBusy(0) && !Turret_Holding(0) && !Holster_HandBusy(0) &&
           !Sg_PumpHeld() && !Reload_GunOpen() && !BlHandle_Busy();
}
static void SignRecord()
{
    const Hand& h = g_hand[0];
    Pose H;
    if (g_sgN >= kSignMax || !h.grip.valid || !HeadPose(H)) return;
    V3 rel = sub(h.grip.pos, H.pos);
    SignSample s;
    s.t = (float)(NowSec() - g_sgT0);
    s.p.x = dot(rel, g_sgF); s.p.y = dot(rel, g_sgR); s.p.z = rel.z;
    if (h.velValid) { s.v.x = dot(h.vel, g_sgF); s.v.y = dot(h.vel, g_sgR); s.v.z = h.vel.z; }
    else s.v.x = s.v.y = s.v.z = 0.0f;
    if (g_sgN > 0) {
        const SgVec& q = g_sgS[g_sgN - 1].p, &o = g_sgS[0].p;
        g_sgPath += len(v3(s.p.x - q.x, s.p.y - q.y, s.p.z - q.z));
        float off = len(v3(s.p.x - o.x, s.p.y - o.y, s.p.z - o.z));
        if (off > g_sgOff) g_sgOff = off;
    }
    g_sgS[g_sgN++] = s;
}
// Once per frame, as soon as the buttons are read (before anything that uses the free hand's grip or trigger, or B):
// Y's presses and releases, the sign being made - and the buttons kept away from everything else meanwhile.
// The order (or the pause) it comes to is given further down, with the game's other buttons.
static bool Sign_FirePointCommand(double now)
{
    void* pc = g_lastPC;
    if (!pc || !UE2_IsLive(pc) || g_offTargetType < 0) return false;
    uint8_t tt = *((uint8_t*)pc + g_offTargetType);
    // Allow brief release-jitter grace if hand moved off the marker right as Y/Grip lifted
    if (tt != 4 && tt != 5 && (now - g_sgPointLastLockAt <= 0.25) && (g_sgPointLastTT == 4 || g_sgPointLastTT == 5)) {
        int offLoc, offRot;
        if (UE2_ActorOffsets(offLoc, offRot)) {
            FRotator* r = (FRotator*)((uint8_t*)pc + offRot);
            FRotator saved = *r;
            *r = g_sgPointLastRot;
            struct { uint8_t ret; uint8_t pad[63]; } sp = {};
            UE2_CallFunction(pc, "SelectTargetType", &sp);
            tt = *((uint8_t*)pc + g_offTargetType);
            if (tt != 4 && tt != 5) *r = saved;
        }
    }
    if (tt == 4 || tt == 5) {
        static int plogs = 0;
        if (OrdersKeepGun() && CallKeepingGun("Use")) {
            g_sgStopUsePending = true;
            Buzz(0, 3000, 0.07);
            if (plogs++ < 400) Log("Hand signal (point): %s (TargetType=%u) - the gun stays",
                                   tt == 4 ? "command initiated on marker" : "squadmate called off marker", tt);
        } else {
            g_sgPointHoldRotUntil = now + 0.15;
            TapKey(g_cfg.keyUse);
            Buzz(0, 3000, 0.07);
            if (plogs++ < 400) Log("Hand signal (point): %s (TargetType=%u) - by Use key",
                                   tt == 4 ? "command initiated on marker" : "squadmate called off marker", tt);
        }
        return true;
    }
    return false;
}
static void Sign_Input()
{
    g_sgOrder = -1; g_sgPause = false;
    if (g_sgStopUsePending) {
        g_sgStopUsePending = false;
        if (g_lastPC && UE2_IsLive(g_lastPC)) {
            uint8_t parms[16] = {};
            UE2_CallFunction(g_lastPC, "StopUse", parms);
        }
    }
    g_sgB.set(eB.down);                                   // (eB.down is the button itself, even while it's blanked)
    g_sgGrip.set(eLGrip.down);                            // (raw free-hand grip before masking)
    auto keep = [](Edge& e, bool& m) { if (m) { if (e.down) e = Edge(); else m = false; } };   // until let go
    if (!g_cfg.handSignals || g_calib || Menu_IsOpen() || VR_InScreenMode() || !g_hand[0].connected) {
        if (g_sgState == SG_SIGN || g_sgState == SG_POINT) g_sgBusyUntil = NowSec() + 0.4;
        g_sgState = SG_IDLE; g_sgN = 0;
        g_sgPointLocked = false; g_sgPointLastLockAt = -10.0; g_sgPointHoldRotUntil = -10.0;
        keep(eLGrip, g_sgMaskGrip); keep(eLTrig, g_sgMaskTrig); keep(eB, g_sgMaskB);
        return;
    }
    static int logs = 0;
    const double now = NowSec();
    bool skipReleaseSign = false;
    if ((eY.down && g_sgB.pressed) || (g_sgB.down && eY.pressed)) {   // Y + B: the pause menu
        g_sgPause = true; g_sgUsed = true; g_sgMaskB = true;
        if (g_sgState == SG_SIGN || g_sgState == SG_POINT) g_sgBusyUntil = now + 0.4;
        g_sgPointLocked = false; g_sgPointLastLockAt = -10.0;
        g_sgState = eY.down ? SG_HELD : SG_IDLE; g_sgN = 0;
        if (logs++ < 400) Log("Hand signal: Y + B - pause menu");
    } else if (eY.pressed) {
        g_sgUsed = false; g_sgT0 = now; g_sgN = 0; g_sgPath = 0.0f; g_sgOff = 0.0f;
        if (!g_sgGrip.down && now - g_sgTapUp < g_cfg.signDoubleTapSec) {   // the second tap: Secure Position, where the gun points now
            g_sgOrder = 2; g_sgUsed = true; g_sgTapUp = -10.0; g_sgState = SG_HELD;
            Buzz(0, 3000, 0.06);
            if (logs++ < 400) Log("Hand signal: Secure Position (Y tapped twice)");
        } else if (SignHandFree()) {
            if (g_sgGrip.down) {
                g_sgState = SG_POINT; g_sgUsed = true; g_sgN = 0;
                g_sgMaskGrip = g_sgMaskTrig = g_sgMaskB = true;
                g_sgPointLocked = false; g_sgPointLastLockAt = -10.0;
                Buzz(0, 1200, 0.025);
                if (logs++ < 400) Log("Hand signal: pointing for squad command (Y + grip)");
            } else {
                Pose H; V3 f = v3(1, 0, 0);
                if (HeadPose(H)) { f = v3(H.F.x, H.F.y, 0.0f); if (len(f) < 0.3f) f = v3(H.U.x, H.U.y, 0.0f); }
                g_sgF = norm(f); g_sgR = v3(-g_sgF.y, g_sgF.x, 0.0f);
                g_sgState = SG_SIGN;
                g_sgMaskGrip = g_sgMaskTrig = true;           // that hand's grip and trigger: nothing else's while it signs
            }
        } else {
            g_sgState = SG_HELD;
            if (logs++ < 400) Log("Hand signal: Y held with that hand busy (holding something / bracing) - no sign");
        }
    } else if (eY.down && ((g_sgState == SG_SIGN && g_sgOff < 0.08f) || g_sgState == SG_HELD) && g_sgGrip.pressed && SignHandFree()) {
        // (v171: not once the hand is on its way through a sign - a fist made for a push is no pointing)
        g_sgState = SG_POINT; g_sgUsed = true; g_sgN = 0; g_sgT0 = now;
        g_sgMaskGrip = g_sgMaskTrig = g_sgMaskB = true;
        g_sgPointLocked = false; g_sgPointLastLockAt = -10.0;
        Buzz(0, 1200, 0.025);
        if (logs++ < 400) Log("Hand signal: pointing for squad command (Y + grip)");
    }
    if (eY.down) g_sgMaskB = true;                        // B with Y held is only ever the pause
    if (g_sgState == SG_POINT && (!eY.down || !g_sgGrip.down)) {
        const bool fired = Sign_FirePointCommand(now);
        if (!fired && (now - g_sgT0) > 0.25) Buzz(0, 900, 0.02);
        g_sgPointLocked = false;
        g_sgBusyUntil = now + 0.35;
        g_sgUsed = true;
        g_sgN = 0;
        g_sgState = eY.down ? SG_HELD : SG_IDLE;
        skipReleaseSign = true;
    }
    if (g_sgState == SG_SIGN && eY.down) {
        SignRecord();
        if (g_sgN > 0 && g_sgS[g_sgN - 1].t > 4.0f) {     // held on and on: not a sign
            g_sgState = SG_HELD; g_sgBusyUntil = now + 0.4; g_sgN = 0;
            if (logs++ < 400) Log("Hand signal: Y held over 4 s - no sign");
        }
    }
    if (eY.released && !skipReleaseSign) {
        const double held = now - g_sgT0;
        if (!g_sgUsed && held < 0.3 && g_sgOff < 0.05f) {
            g_sgTapUp = now;                              // a tap - the first of two?
        } else if (g_sgState == SG_SIGN && !g_sgUsed) {
            char how[400];
            SignParams P = { g_cfg.signPushSpeed, g_cfg.signPushCm, g_cfg.signDropCm, g_cfg.signHighCm, g_cfg.signCircleDeg };
            int o = SignClassify(g_sgS, g_sgN, g_sgPath, P, how, sizeof(how));
            if (o >= 0) {
                g_sgOrder = o;
                Buzz(0, 3000, 0.07);
                ++g_sgId; SignDump(g_sgId, o);
                if (logs++ < 400) Log("Hand signal #%d: %s - %s", g_sgId, kSignOrder[o], how);
            } else if (g_sgOff >= 0.08f) {                // a sign, but none of them: two short buzzes
                Buzz(0, 1400, 0.04); BuzzLater(0, 0.11, 1400, 0.04);
                ++g_sgId; SignDump(g_sgId, -1);
                if (logs++ < 400) Log("Hand signal #%d: not one of them - %s", g_sgId, how);
            }
        }
        if (g_sgState == SG_SIGN) g_sgBusyUntil = now + 0.4;   // (the arm coming back down isn't a punch)
        g_sgState = SG_IDLE; g_sgN = 0;
    }
    keep(eLGrip, g_sgMaskGrip); keep(eLTrig, g_sgMaskTrig); keep(eB, g_sgMaskB);
}

static bool g_reviveUsing = false;   // manual revive tool: right trigger currently holding Use on a downed squadmate
static bool BlHandle_LockedLoaded(); // DC-17m blaster has a live cell seated but charging handle is locked forward

void Motion_PumpInput(void* engine, void* viewport)
{
    g_engine = engine; g_viewport = viewport;
    g_moveOn = false;                                // (until the stick moves you below - not with the menu open...)
    if (!g_cfg.motionControls || !VR_Ready()) return;
    ServiceTaps();
    FrontLog();                                      // (v158: whether the game's window came to the front when asked)
    if (!GameHasFocus()) ReleaseAll();
    if (Bindings_Update()) ReleaseAll();             // (a key RCVR presses moved with the game's own bindings: none left held)

    bool left = g_cfg.leftHanded;
    {
        double t0 = NowSec();
        UpdateHand(left ? 1 : 0, vr::TrackedControllerRole_LeftHand);
        UpdateHand(left ? 0 : 1, vr::TrackedControllerRole_RightHand);
        VR_FrameTime(FT_PADS, (NowSec() - t0) * 1000.0);     // (the hitch log)
    }
    BodyCal_Update();                                // (the T-pose calibration, with the menu open)
    const vr::VRControllerState_t& R = g_hand[1].st;
    const vr::VRControllerState_t& L = g_hand[0].st;

    static double lastMs = 0;
    double nowMs = NowSec() * 1000.0;                // (the high-resolution clock: GetTickCount steps 15.6 ms, so a smooth turn juddered)
    float dt = lastMs > 0 ? (float)((nowMs - lastMs) / 1000.0) : 0.0f;
    if (dt > 0.1f) dt = 0.1f;
    if (dt < 0.0f) dt = 0.0f;
    lastMs = nowMs;

    eRTrig.set(Trigger(R, eRTrig.down)); eRGrip.set(Grip(R, eRGrip.down));
    eA.set(Btn(R, vr::k_EButton_A)); eB.set(Btn(R, vr::k_EButton_ApplicationMenu));
    eRClick.set(Btn(R, vr::k_EButton_SteamVR_Touchpad));
    eLTrig.set(Trigger(L, eLTrig.down)); eLGrip.set(Grip(L, eLGrip.down));
    eX.set(Btn(L, vr::k_EButton_A)); eY.set(Btn(L, vr::k_EButton_ApplicationMenu));
    eLClick.set(Btn(L, vr::k_EButton_SteamVR_Touchpad));
    Sign_Input();                                    // Y: squad hand signals (keeps that hand's grip / trigger and B
                                                     // from everything below while it signs)
    LaserPump();                                     // a menu up: the laser pointer (each hand's pointer and trigger)
    Scav_Input(dt);                                  // first of all: a squeeze on a droid on your face tears it off
    Turret_Input(dt);                                // on a turret: a squeeze takes hold of its gun
    Grenade_Input(dt);                               // then: a squeeze on a grenade takes it (either hand)
    Module_Input(dt);                                // then: a squeeze on an attachment module takes that, not a cell
    Reload_Input(dt);                                // before the brace: a squeeze at your chest takes a power cell
    Holster_Input(dt);                               // the gun hand's grip takes guns from your body / puts them back
    UpdateTwoHand();
    Scope_Update();                                  // (with the gun's final pose)
    float rx = R.rAxis[0].x, ry = R.rAxis[0].y, lx = L.rAxis[0].x, ly = L.rAxis[0].y;
    Turret_Stick(lx);                                // (on a turret: a rail gun's run)
    eRUp.set(ry > (eRUp.down ? 0.4f : 0.75f));
    eRDown.set(ry < (eRDown.down ? -0.4f : -0.75f));
    eRLeft.set(rx < (eRLeft.down ? -0.4f : -0.75f));
    eRRight.set(rx > (eRRight.down ? 0.4f : 0.75f));

    {   // diagnostics every 5 s while playing
        static DWORD nextDiag = 0;
        if (g_hand[1].grip.valid && GetTickCount() >= nextDiag && !VR_InScreenMode()) {
            nextDiag = GetTickCount() + 5000;
            V3 p = g_hand[1].grip.pos, f = g_hand[1].aim.F, gr, gu;
            GunAxes(f, gr, gu);                          // (the aim: down the barrel of the gun as it's turned in your hand)
            Log("Right hand: %.2f m fwd, %.2f m right, %.2f m up of the head origin; barrel dir (%.2f, %.2f, %.2f)%s; motion %s",
                p.x, p.y, p.z, f.x, f.y, f.z, g_twoHanded ? " [two-handed]" : "", Motion_Active() ? "active" : "inactive");
        }
    }

    // The right stick (the gun hand's) held in this long: the RCVR menu (below) - or the end of the calibration.
    static const double kMenuHoldSec = 0.8;
    static double rcDownAt = 0.0;
    static bool rcHeld = false;

    // ---- calibration mode (F12): move the gun on your hand, save per weapon
    // (v164) Every button moves the gun here, so nothing else hears them - the RCVR menu neither, whose own item was said to
    // end it: without a keyboard (F12) there was no way out, and each try at the menu (the right stick in) turned the gun
    // another 90 degrees. Now the right stick held in saves and ends it, as it closes the menu, and a card beside the gun
    // says so. It ends by itself (saved) where the controllers are needed: the RCVR menu opened (numpad +), the game's
    // menus and loading screens, being down and waiting for a revive.
    static bool f12 = false;
    static char calFor[64] = "";                     // the gun being calibrated
    static bool rcCal = false;                       // the right stick went in during it (not before: held from the menu)
    // Buttons already down as calibration starts - the trigger pull that picked "Calibrate held gun" in the menu, an A
    // held from it - aren't calibration input until they're let go. (Before v150 that pull was also the right trigger's
    // quick turn: every calibration from the menu began with the gun pitched 90 degrees.)
    static unsigned calHeld = 0;
    enum { CH_RTRIG = 1, CH_A = 2, CH_B = 4, CH_X = 8, CH_Y = 16, CH_RCLICK = 32, CH_LCLICK = 64 };
    bool f12now = (GetAsyncKeyState(g_cfg.calibKey) & 0x8000) != 0;
    auto calibEnd = [&](const char* how) {
        g_calib = false; rcCal = false;
        rcHeld = true; g_swallowBtns = true;         // (what's still held down as it ends isn't for the menu or the game)
        ReleaseAll(); g_moveX = g_moveY = 0;
        Menu_CalibCard(false);
        if (calFor[0]) SaveWeaponCfg(GetWeaponCfg(calFor));
        Buzz(1, 2500, 0.06); BuzzLater(1, 0.14, 2500, 0.06);
        Log("Weapon calibration OFF, saved (%s)", how);
    };
    const bool calToggle = (f12now && !f12 && GameHasFocus()) || g_calibToggleReq;   // (v163: not one typed in another program)
    g_calibToggleReq = false;
    if (calToggle && g_calib) calibEnd(f12now ? "F12" : "the menu item");
    else if (calToggle && !Motion_CanCalibrate()) {
        Buzz(1, 400, 0.02); BuzzLater(1, 0.07, 400, 0.02);
        Log("Weapon calibration: not now - %s", g_weaponName[0] ? "the game's menu or a loading screen is up" : "no gun in your hand yet");
    } else if (calToggle) {
        g_calib = true; rcCal = false;
        snprintf(calFor, sizeof(calFor), "%s", g_weaponName);
        ReleaseAll(); g_moveX = g_moveY = 0;
        Menu_CalibCard(true);
        Buzz(1, 2000, 0.06);
        calHeld = (eRTrig.down ? CH_RTRIG : 0) | (eA.down ? CH_A : 0) | (eB.down ? CH_B : 0) | (eX.down ? CH_X : 0) |
                  (eY.down ? CH_Y : 0) | (eRClick.down ? CH_RCLICK : 0) | (eLClick.down ? CH_LCLICK : 0);
        Log("Weapon calibration ON for '%s' - right stick: forward/right, left stick: up / yaw, A/B: pitch, X/Y: roll; "
                         "quick 90 deg turns: right stick click = yaw, left stick click = roll, right trigger = pitch; hold left grip + right stick = size. Right stick held in, or F12, saves and ends it.%s",
                         g_weaponName, calHeld ? " (buttons held as it started wait to be let go)" : "");
    }
    f12 = f12now;
    if (g_calib) {
        const char* why = Menu_IsOpen() ? "the RCVR menu opened" : VR_InScreenMode() ? "the game's menu or a loading screen" :
                          CalibDowned() ? "you're down: the controllers are for the revive menu" : nullptr;
        if (!why) {
            if (eRClick.pressed) { rcCal = true; rcDownAt = NowSec(); }
            if (rcCal && eRClick.down && NowSec() - rcDownAt >= kMenuHoldSec) why = "right stick held in";
        }
        if (why) { calibEnd(why); if (!Menu_IsOpen() && !VR_InScreenMode()) { ServiceBuzz(); return; } }
    }
    if (g_calib) {
        rcHeld = true;                               // (a stick click in here is never the menu's or the headlamp's after it)
        ServiceBuzz();
        if (strcmp(calFor, g_weaponName) != 0) {     // (the game changed your gun: the one you'd moved is saved)
            if (calFor[0]) SaveWeaponCfg(GetWeaponCfg(calFor));
            snprintf(calFor, sizeof(calFor), "%s", g_weaponName);
        }
        auto live = [](unsigned bit, bool down) { if (!down) calHeld &= ~bit; return down && !(calHeld & bit); };
        const bool bA = live(CH_A, eA.down), bB = live(CH_B, eB.down), bX = live(CH_X, eX.down), bY = live(CH_Y, eY.down);
        const bool rTrig = live(CH_RTRIG, eRTrig.down) && eRTrig.pressed;
        const bool rClick = rcCal && eRClick.released;   // (as it comes back up: held in, it ends the calibration)
        if (eRClick.released) rcCal = false;
        const bool lClick = live(CH_LCLICK, eLClick.down) && eLClick.pressed;
        if (g_weaponName[0]) {
            WeaponCfg* w = GetWeaponCfg(g_weaponName);
            auto dz = [](float v) { return fabsf(v) < 0.2f ? 0.0f : v; };
            if (eRClick.down) rx = ry = 0.0f;        // (a stick pressed in leans a little: the gun stays where it is)
            if (eLClick.down) lx = ly = 0.0f;
            if (eLGrip.down) {                       // hold left grip: right stick up/down = size
                w->base *= 1.0f + dz(ry) * 0.6f * dt;
                if (w->base < 0.1f) w->base = 0.1f; if (w->base > 4.0f) w->base = 4.0f;
                w->scale = w->base * GunMul(w);
            } else { w->gx += dz(ry) * 8.0f * dt;  w->gy += dz(rx) * 8.0f * dt; }
            w->gz += dz(ly) * 8.0f * dt;
            w->yaw += dz(lx) * 20.0f * dt;
            if (bA) w->pitch += 20.0f * dt; if (bB) w->pitch -= 20.0f * dt;
            if (bX) w->roll  += 20.0f * dt; if (bY) w->roll  -= 20.0f * dt;
            if (rClick) { w->yaw  += 90.0f; if (w->yaw  >= 360) w->yaw  -= 360; Log("Calibration: yaw %.0f", w->yaw); }
            if (lClick) { w->roll += 90.0f; if (w->roll >= 360) w->roll -= 360; Log("Calibration: roll %.0f", w->roll); }
            if (rTrig)  { w->pitch += 90.0f; if (w->pitch >= 360) w->pitch -= 360; Log("Calibration: pitch %.0f", w->pitch); }
        }
        return;
    }

    // ---- the RCVR menu from the controllers: the right stick (the gun hand's) held in for 0.8 s opens it, anywhere -
    // in the game, its menus or the RCVR menu itself (where it closes it again). A shorter press is the stick click's
    // own (the headlamp), sent as the stick comes back up.
    bool rcTap = false;
    if (eRClick.pressed) { rcDownAt = NowSec(); rcHeld = false; }
    if (eRClick.down && !rcHeld && NowSec() - rcDownAt >= kMenuHoldSec) {
        rcHeld = true;
        Menu_Toggle();
        Buzz(1, 2000, 0.06);
        static int ml = 0;
        if (ml++ < 8) Log("RCVR menu: right stick held in - menu %s", Menu_IsOpen() ? "open" : "closed");
    }
    if (eRClick.released && !rcHeld) rcTap = true;

    // ---- RCVR settings menu open: the controllers drive it
    if (Menu_IsOpen()) {
        ReleaseAll(); g_moveX = g_moveY = 0;
        ServiceBuzz();                               // (the buzz as it opened - the game's own UpdateMelee doesn't run here)
        float sx = fabsf(rx) > fabsf(lx) ? rx : lx, sy = fabsf(ry) > fabsf(ly) ? ry : ly;
        int dir = sy > 0.6f ? 1 : sy < -0.6f ? 2 : sx < -0.6f ? 3 : sx > 0.6f ? 4 : 0;
        static int lastDir = 0, reps = 0; static DWORD next = 0;
        DWORD now = GetTickCount();
        if (dir && (dir != lastDir || now >= next)) {
            reps = dir != lastDir ? 0 : reps + 1;
            Menu_Nav(dir == 1 ? -1 : dir == 2 ? 1 : 0, dir == 3 ? -1 : dir == 4 ? 1 : 0, false, false, reps);
            next = now + (dir != lastDir ? 380 : (reps > 12 ? 40 : 110));
        }
        lastDir = dir;
        bool trigSelects = !g_cfg.laserPointer || !Laser_Working();   // (with the laser, a trigger clicks where it points)
        if (eA.pressed || eX.pressed || (trigSelects && (eRTrig.pressed || eLTrig.pressed))) Menu_Nav(0, 0, true, false, 0);
        if (eB.pressed || eY.pressed) Menu_Nav(0, 0, false, true, 0);
        return;
    }

    // (v158) A button meant for the game while its window isn't in front: no key reaches the game then (RCVR sends
    // none into another window), so the game's window is brought to the front instead - the press itself is dropped.
    if (!GameHasFocus() && (eA.pressed || eB.pressed || eX.pressed || eY.pressed || eRTrig.pressed || eLTrig.pressed))
        RCVR_BringGameToFront(VR_InScreenMode() ? "a controller button on the game's menu" : "a controller button");

    // ---- menus / loading screens: drive the menu with arrows / Enter / Escape
    static bool inMenu = false;
    if (VR_InScreenMode()) {
        if (!inMenu) { ReleaseAll(); g_moveX = g_moveY = 0; inMenu = true; }
        ServiceBuzz();                               // (the buzz as the RCVR menu closed, back on the game's menu)
        static DWORD nextRepeat = 0; static int lastDir = 0;
        float sx = fabsf(rx) > fabsf(lx) ? rx : lx, sy = fabsf(ry) > fabsf(ly) ? ry : ly;
        int dir = sy > 0.6f ? IK_Up : sy < -0.6f ? IK_Down : sx < -0.6f ? IK_Left : sx > 0.6f ? IK_Right : 0;
        if (dir && dir != lastDir && !GameHasFocus()) RCVR_BringGameToFront("the stick on the game's menu");   // (v158, as above)
        DWORD now = GetTickCount();
        if (dir && (dir != lastDir || now >= nextRepeat)) {
            TapKey(dir); nextRepeat = now + (dir != lastDir ? 400 : 140);
            ++g_menuKeys;                            // (the laser lets go of the game's mouse: laser.cpp)
        }
        lastDir = dir;
        bool trigEnter = !g_cfg.laserPointer || !Laser_Working();     // (with the laser, the trigger clicks where it points)
        if (eA.pressed || (trigEnter && eRTrig.pressed)) TapKey(IK_Enter);
        if (eB.pressed || eY.pressed) TapKey(IK_Escape);
        return;
    }
    if (inMenu) {
        ReleaseAll(); inMenu = false;
        if (eRTrig.down || eLTrig.down || eA.down) g_swallowBtns = true;   // (the press that left the menu doesn't fire or jump)
    }
    if (!g_hand[1].connected) { ReleaseAll(); g_moveX = g_moveY = 0; return; }

    // ---- downed, waiting for a revive: the game's own menu (UHelmet::DoIncapMenu - revive orders to the
    // squad, load the last save). It reads the Up / Down arrows and Enter from the keyboard state, so:
    // either stick up / down moves through it, A, X or the right trigger picks. Nothing else is sent.
    bool downed = false;
    { const char* s = g_ctrlState; for (; *s; ++s) if (_strnicmp(s, "incapac", 7) == 0) { downed = true; break; } }
    {
        static bool wasDowned = false;
        if (downed != wasDowned) {
            ReleaseAll(); g_moveX = g_moveY = 0;
            g_crouchToggle = false;                          // (back on your feet standing)
            Log(downed ? "Downed: sticks up/down choose in the revive menu, A / X / right trigger selects" : "Back on your feet");
            wasDowned = downed;
        }
    }
    if (downed) {
        static DWORD nextRepeat = 0; static int lastDir = 0; static int logs = 0;
        float sy = fabsf(ry) > fabsf(ly) ? ry : ly;
        int dir = sy > 0.6f ? IK_Up : sy < -0.6f ? IK_Down : 0;
        DWORD now = GetTickCount();
        if (dir && (dir != lastDir || now >= nextRepeat)) {
            TapKey(dir); nextRepeat = now + (dir != lastDir ? 450 : 300);
            if (logs++ < 10) Log("Revive menu: %s", dir == IK_Up ? "up" : "down");
        }
        lastDir = dir;
        if (eA.pressed || eX.pressed || eRTrig.pressed) { TapKey(IK_Enter); if (logs++ < 10) Log("Revive menu: select"); }
        if (g_cfg.handSignals ? g_sgPause : eY.pressed) TapKey(g_cfg.keyMenu);   // pause menu still works (Y + B with
                                                                                  // hand signals on)
        UpdateMelee();                                       // (keeps the haptics serviced)
        return;
    }

    // The RCVR menu just closed on a button press (picking a gun, Close, B): that press is not for the game.
    if (g_swallowBtns) {
        if (eRTrig.down || eLTrig.down || eA.down || eB.down || eX.down || eY.down) { ReleaseAll(); UpdateMelee(); return; }
        g_swallowBtns = false;
    }
    // ---- gameplay buttons (game default keys, see README)
    bool canFire = Reload_CanFire() && !Module_BlocksFire() && !Scav_HandBusy(1) && !Revive_Holding();   // physical reload: no cell / empty cell
                                                             // = no shot (nor while a module is half on or coming off, nor
                                                             // with a droid or revive tool in the gun hand)
    bool gunOut = Holster_GunOut();                          // holsters: an empty hand can't fire
    HoldKey(g_cfg.keyFire,     (eRTrig.down || Turret_LeftFires()) && canFire && gunOut);   // right trigger: fire (on a
                                                             // turret, the left one too while that hand holds its gun)
    BcCharge_Input(eRTrig.down && canFire && gunOut);        // the bowcaster: its charged shot felt in the hand
    RlShellsHide();                                          // the rocket launcher: its first-person gun's rockets out of sight
    if (eRTrig.pressed && !canFire && gunOut) {              // ...just the click
        Reload_Dry();
        static int bl = 0;
        if (BareInHand() && bl++ < 6) Log("Attachments: trigger on the bare DC-17 core - put the blaster barrel (or a module) on it to fire");
        if (KeptInHand() && bl++ < 6) Log("Attachments: trigger on the bare DC-17 core - its blaster is empty: put a module on it to fire");
        static int sgl = 0;
        if (Sg_NeedsPump() && sgl++ < 4) Log("Physical reload: the shotgun needs pumping - pull its handle back and push it forward");
        static int bhl = 0;
        if (BlHandle_LockedLoaded() && bhl++ < 8) Log("Physical reload: DC-17m charging handle is locked forward - pull it back with your free hand's grip to chamber");
    }
    // right grip: melee / alt-fire (and physical melee). With holsters the grip holds the gun instead.
    HoldKey(g_cfg.keyAltFire,  (eRGrip.down && !g_cfg.holsters) || GetTickCount() < g_meleeTapUntil);
    HoldKey(g_cfg.keyJump,     eA.down);                     // A: jump
    HoldKey(g_cfg.keyReload,   eB.down && !Reload_Manages() && gunOut);   // B: reload (physical reload: B ejects the cell instead)
    bool dual = DualMode() && (!Holster_On() || g_lHold);    // holsters: only once the second pistol is in your hand
    HoldKey(g_cfg.keyGrenade,  eLTrig.down && !dual && Grenade_ButtonOK() && !Scav_Holding(0) && !Turret_Holding(0) && !Turret_FPView());   // left trigger: throw grenade (dual pistols: fire
                                                             // the left one; physical grenades: arms the one in that hand)
    DualUpdate(dt);
    // Manual hip-holstered revive tool: while held in gun hand, right trigger revives a downed squadmate (TargetType == 3)
    {
        static DWORD nextHealBuzz = 0;
        static int rLogs = 0;
        if (Revive_Holding()) {
            const uint8_t tt = (g_offTargetType >= 0 && g_lastPC && UE2_IsLive(g_lastPC)) ? *((uint8_t*)g_lastPC + g_offTargetType) : 0;
            const bool inUsing = g_ctrlState[0] && strstr(g_ctrlState, "Using") != nullptr;
            const bool canRevive = (tt == 3) || (g_reviveUsing && inUsing);
            const bool wasUsing = g_reviveUsing;
            g_reviveUsing = eRTrig.down && (canRevive || (g_reviveUsing && tt == 3));
            if (g_reviveUsing && !wasUsing && rLogs++ < 20)
                Log("Revive tool: reviving squadmate (right trigger)");
            if (eRTrig.pressed && !canRevive) {
                Buzz(1, 500, 0.015);
                if (rLogs++ < 20) Log("Revive tool: point at a downed squadmate and hold right trigger to revive (TargetType=%u)", tt);
            }
            if (g_reviveUsing && g_cfg.haptics && (inUsing || tt == 3) && GetTickCount() >= nextHealBuzz) {
                Buzz(1, 1200, 0.025);
                nextHealBuzz = GetTickCount() + 90;
            }
        } else {
            g_reviveUsing = false;
        }
    }
    // X: use / interact. On a squad marker - sending a squadmate to a position, or calling him off it (TargetType
    // TGT_Marker 4 / TGT_MarkerCancel 5) - with OrderKeepsGun the game's Use is called directly instead of its key, as
    // the orders are: CTPlayer.Use gives the marker's order (ExecuteMarker), and its hand-signal animation, which would
    // put the gun away, is skipped (StartHandSignal's SwitchWeapon). StopUse follows as X comes up, as the key's would.
    // Anything else (panels, charges, bacta, turrets, healing) still goes through the key: those need the game's own
    // hand-signal "weapon" (the demolition plunger fires from it, for one).
    {
        static bool xDirect = false;
        if (eX.pressed) {
            xDirect = false;
            const uint8_t tt = (g_offTargetType >= 0 && g_lastPC && UE2_IsLive(g_lastPC)) ? *((uint8_t*)g_lastPC + g_offTargetType) : 0;
            if (OrdersKeepGun() && (tt == 4 || tt == 5) && CallKeepingGun("Use")) {
                xDirect = true;
                static int xl = 0;
                if (xl++ < 20) Log("Squad marker: %s by X - the gun stays", tt == 4 ? "a squadmate sent to it" : "called off it");
            }
        }
        if (xDirect && !eX.down) {
            uint8_t parms[16] = {};
            if (g_lastPC && UE2_IsLive(g_lastPC)) UE2_CallFunction(g_lastPC, "StopUse", parms);
            xDirect = false;
        }
        HoldKey(g_cfg.keyUse, (eX.down && !xDirect) || g_reviveUsing);
    }
    if (eX.pressed) g_useTapMs = GetTickCount() | 1;         // (v161: the log says what a press on a pickup came to - PickupWatch)
    if (g_cfg.handSignals ? g_sgPause : eY.pressed) TapKey(g_cfg.keyMenu);   // Y: pause menu (hand signals on: Y + B)
    if (rcTap) TapKey(g_cfg.keyHeadlamp);                    // right stick click (a tap - held in, it's the RCVR menu): headlamp
    UpdateMelee();
    // ---- squad orders (the game's F1-F4): hold the left stick in + flick the right stick.
    //   up = Search & Destroy, left = Form Up, right = Secure Position, down = Recall
    static Edge eLUp, eLDown, eLLeft, eLRight;
    eLUp.set(ly > (eLUp.down ? 0.4f : 0.75f));     eLDown.set(ly < (eLDown.down ? -0.4f : -0.75f));
    eLLeft.set(lx < (eLLeft.down ? -0.4f : -0.75f)); eLRight.set(lx > (eLRight.down ? 0.4f : 0.75f));
    static bool lclickUsed = false;
    if (eLClick.pressed) lclickUsed = false;
    bool orderMode = eLClick.down || downed;
    int order = -1;                                          // (the game's F1-F4 out of the box: g_keyOrder, bindings.cpp)
    if (orderMode) {
        if (eRUp.pressed    || (downed && eLUp.pressed))    order = 0;      // F1 Search & Destroy
        if (eRLeft.pressed  || (downed && eLLeft.pressed))  order = 1;      // F2 Form Up
        if (eRRight.pressed || (downed && eLRight.pressed)) order = 2;      // F3 Secure Position
        if (eRDown.pressed  || (downed && eLDown.pressed))  order = 3;      // F4 Recall
    }
    bool bySign = false;
    if (order < 0 && g_sgOrder >= 0) { order = g_sgOrder; bySign = true; }   // ...or a hand signal (Sign_Input)
    if (order >= 0) {
        const bool direct = OrdersKeepGun() && OrderKeepingGun(order);   // (the gun stays: no hand-signal animation)
        if (!direct) TapKey(g_keyOrder[order]);
        if (!bySign) lclickUsed = true;
        static int ol = 0;
        static const char* nm[4] = { "Search & Destroy", "Form Up", "Secure Position", "Recall" };
        if (ol++ < 400) Log("Squad order: %s%s%s", nm[order], bySign ? " (hand signal)" : downed ? " (while down)" : "",
                            direct ? "" : " - by its key");
    }
    bool& crouch = g_crouchToggle;
    if (eLClick.released && !lclickUsed) crouch = !crouch;  // left stick click (tap): crouch toggle
    if (downed) crouch = false;
    PhysCrouchUpdate();                                      // ...or crouch for real
    HoldKey(g_cfg.keyCrouch, crouch || g_physCrouch);
    // ---- haptics: only while the weapon is really firing (not while reloading, switching or empty).
    // The weapon's UnrealScript state tells us; until a state name has been seen, fall back to the trigger.
    {
        DWORD now = GetTickCount();
        static char lastState[64] = "?";
        static bool haveStates = false;
        static int  stateLogs = 0;
        static bool wasFiring = false;
        const char* st = (g_weaponActor && now - g_weaponSeenMs < 1000) ? UE2_StateName(g_weaponActor) : nullptr;
        auto has = [](const char* s, const char* w) {
            for (; *s; ++s) { int i = 0; while (w[i] && s[i] && tolower((unsigned char)s[i]) == w[i]) ++i; if (!w[i]) return true; }
            return false;
        };
        if (st && strncmp(st, lastState, sizeof lastState - 1) != 0) {
            if (stateLogs < 40) { ++stateLogs; Log("Weapon state: '%s'%s", st, eRTrig.down ? " (trigger held)" : ""); }
            strncpy(lastState, st, sizeof lastState - 1);
            if (*st) haveStates = true;
        }
        bool firing;
        if (Turret_Active())                                 // (a turret's shots are felt by its own code)
            firing = false;
        else if (haveStates && st)
            firing = (has(st, "fir") || has(st, "shoot") || has(st, "burst")) && !has(st, "reload") && !has(st, "empty") && !has(st, "dry");
        else
            firing = eRTrig.down;
        if (g_cfg.haptics) {
            vr::IVRSystem* sys = VR_System();
            static DWORD nextBuzz = 0;
            auto pulse = [&](int h, unsigned short us) {
                if (sys && g_hand[h].connected) HapticPulse(sys, g_hand[h].idx, us);
            };
            if (firing && !wasFiring) { pulse(1, 3500); if (g_twoHanded) pulse(0, 2000); nextBuzz = now + 110; }
            else if (firing && now >= nextBuzz) { pulse(1, 1200); if (g_twoHanded) pulse(0, 700); nextBuzz = now + 95; }
        }
        if (firing && !wasFiring) g_rightShotT = NowSec();
        wasFiring = firing;
    }
    ExtraHaptics(dt);                                        // jumping and landing, your hits, footsteps (explosions: Motion_Explosion)

    if (!orderMode) {
        if (Scope_Engaged() && Scope_HaveImage()) {          // looking through the sniper scope: right stick up/down zooms
            if (eRUp.pressed)   Scope_ZoomStep(+1);
            if (eRDown.pressed) Scope_ZoomStep(-1);
        } else if (g_cfg.stickWeaponSwitch) {                // right stick up/down: next / previous weapon (unless turned off)
            if (eRUp.pressed)   TapKey(g_keyNextWeapon);         // (the mouse wheel out of the box)
            if (eRDown.pressed) TapKey(g_keyPrevWeapon);
        }
    }

    // ---- turning (body yaw)
    float yawBeforeTurn = g_bodyYaw;
    if (orderMode) {}                                         // the right stick is giving orders
    else if (g_cfg.snapTurn) {
        if (eRRight.pressed) g_bodyYaw += g_cfg.snapAngle * kDeg;
        if (eRLeft.pressed)  g_bodyYaw -= g_cfg.snapAngle * kDeg;
    } else if (fabsf(rx) > 0.2f) {
        g_bodyYaw += (rx - (rx > 0 ? 0.2f : -0.2f)) / 0.8f * g_cfg.smoothTurnSpeed * kDeg * dt;
    }
    if (g_bodyYaw != yawBeforeTurn && Turret_HoldingAny())   // holding a turret's gun: round the turret, the gun with you
        g_bodyYaw = yawBeforeTurn + Turret_Orbit(g_bodyYaw - yawBeforeTurn);
    if (g_bodyYaw >  kPi) g_bodyYaw -= 2 * kPi;
    if (g_bodyYaw < -kPi) g_bodyYaw += 2 * kPi;

    // ---- movement: left stick, relative to where you look (or the left hand), in the aim frame
    float mag = sqrtf(lx * lx + ly * ly);
    g_moveOn = false;
    if (mag < 0.15f) { g_moveX = g_moveY = 0; HoldKey(g_keyWalk, false); }
    else {
        float m = (mag - 0.15f) / 0.85f; if (m > 1) m = 1;
        float stickAng = atan2f(lx, ly);                     // 0 = forward, + = right
        float refYaw = 0, headYaw = 0; bool headOk = false;  // tracking-space yaw of the reference, and of your head
        float yaw0, pos0[3]; VR_RecenterBasis(yaw0, pos0);
        {
            vr::TrackedDevicePose_t hp = VR_Poses()[vr::k_unTrackedDeviceIndex_Hmd];
            if (hp.bPoseIsValid) { Pose h = ToPose(hp.mDeviceToAbsoluteTracking); headYaw = atan2f(h.F.y, h.F.x); headOk = true; }
        }
        if (g_cfg.moveRelativeTo == 1 && g_hand[0].grip.valid) refYaw = atan2f(g_hand[0].grip.F.y, g_hand[0].grip.F.x);
        else refYaw = headYaw;
        float aimYaw = 0;
        V3 F, Rr, U;
        if (GunAxes(F, Rr, U)) aimYaw = atan2f(F.y, F.x);
        float rel = refYaw + stickAng - aimYaw;               // direction relative to the controller yaw the game moves along
        g_moveY = cosf(rel) * m; g_moveX = sinf(rel) * m;
        g_moveOn = true; g_moveRoomYaw = refYaw + stickAng; g_moveWorldYaw = g_moveRoomYaw + g_bodyYaw;   // (the full body's legs)
        g_moveStick = headOk ? atan2f(sinf(refYaw + stickAng - headYaw), cosf(refYaw + stickAng - headYaw)) : stickAng;
        HoldKey(g_keyWalk, m < 0.5f);                        // gentle push: walk (Shift out of the box)
    }
    if (g_offBaseY < 0) {                                     // no analog axes: digital WASD
        HoldKey('W', g_moveY >  0.38f); HoldKey('S', g_moveY < -0.38f);
        HoldKey('D', g_moveX >  0.38f); HoldKey('A', g_moveX < -0.38f);
    }
}

// The game's units for a body-sized distance at your Head & hand scale (WorldScale): 1 at 95, the game's own. Your head
// and hands are drawn at that scale, so a distance in front of them (how near the crosshair comes) goes with it.
static float BodyUnits() { return g_cfg.worldScale > 1.0f ? g_cfg.worldScale / 95.0f : 1.0f; }
static float ExactGunK();
static bool DrawnMuzzle(int hand, V3& out);
// Where the shots leave the gun: the muzzle of the model in your hand, as it's drawn (DrawnMuzzle, below with the
// guns' models). Without one to measure (the first-person gun), this far in front of your hand along the barrel:
// MuzzleForward is for the gun as it's drawn at 95 in your own hand's size; the gun is drawn bigger or smaller with
// your Head & hand scale, your glove size and the full body's own hands, and so is this. (v143: the shots left from
// this line through your palm - below the barrel, and short of its end with the full body's bigger guns.)
static float MuzzleFwd()
{
    float ref = 95.0f * Hands_UnitMetres(), k = ExactGunK();     // world units per model unit: as drawn, and at 95
    float r = (ref > 0.0f && k > 0.0f) ? k / ref : BodyUnits();
    if (!(r > 0.1f)) r = 0.1f;
    if (r > 4.0f) r = 4.0f;
    return g_cfg.muzzleForward * r;
}
// What the gun points at, as far down the barrel line as the game's trace (from your eye, along the aim) found it:
// its depth past the muzzle. The crosshair is drawn there, so both eyes see it on what you aim at, and the sniper scope
// converges there. It used to go that far past the muzzle - as far behind the target as your hand and barrel are in
// front of your eyes (some 60 cm at 95, more at a smaller Head & hand scale): two crosshairs on a near enemy.
// Never nearer than 40 units (at 95) in front of the muzzle, nor past 10000.
bool  UE2_TraceLine(void* actor, const FVector& start, const FVector& end, FVector* hitLoc);
static float AimDepth(void* pc, V3 muzzle, V3 Fw)
{
    float t = 2000.0f;
    FVector hit;
    if (UE2_TargetLocation(pc, hit)) t = dot(sub(v3(hit.X, hit.Y, hit.Z), muzzle), Fw);
    // ...or nearer, where the barrel's own line meets the world (v155: the shots go down the barrel - ShotsDownBarrel - so
    // on a floor or a wall seen at a slant they land there, short of what your eye's line hit)
    if (g_cfg.shotsDownBarrel && t > 1.0f && t == t) {
        const float reach = t < 10000.0f ? t : 10000.0f;
        const FVector s0 = { muzzle.x, muzzle.y, muzzle.z }, s1 = { muzzle.x + Fw.x * reach, muzzle.y + Fw.y * reach, muzzle.z + Fw.z * reach };
        FVector wh;
        if (UE2_TraceLine(g_viewActor, s0, s1, &wh)) {
            const float tw = dot(sub(v3(wh.X, wh.Y, wh.Z), muzzle), Fw);
            if (tw == tw && tw < t) t = tw;
        }
    }
    float lo = 40.0f * BodyUnits();
    if (!(t > lo)) t = lo;                                   // (also a NaN)
    if (t > 10000.0f) t = 10000.0f;
    return t;
}

// Pointing ray along the free hand's index finger (matching GetHandsNow hand trims).
static bool Sign_PointRay(V3& originW, V3& dirW)
{
    const Hand& h = g_hand[0];
    if (!g_haveEye || !h.grip.valid || !h.aim.valid) return false;
    V3 F = ToWorldDir(h.aim.F), R = ToWorldDir(h.aim.R), U = ToWorldDir(h.aim.U);
    const bool left = !g_cfg.leftHanded;
    const float sgn = left ? -1.0f : 1.0f;
    if (g_cfg.handPitch) { F = RotAxis(F, R, g_cfg.handPitch * kDeg); U = RotAxis(U, R, g_cfg.handPitch * kDeg); }
    if (g_cfg.handYaw)   { F = RotAxis(F, U, sgn * g_cfg.handYaw * kDeg); R = RotAxis(R, U, sgn * g_cfg.handYaw * kDeg); }
    if (g_cfg.handRoll)  { R = RotAxis(R, F, sgn * g_cfg.handRoll * kDeg); U = RotAxis(U, F, sgn * g_cfg.handRoll * kDeg); }
    dirW = norm(F);
    originW = add(ToWorldPos(h.grip.pos), mul(dirW, 0.10f * g_cfg.worldScale));
    return true;
}

static bool Sign_PointAim(FRotator& outRot, V3* outHit)
{
    V3 originW, dirW;
    if (!Sign_PointRay(originW, dirW)) return false;
    const float reach = 4000.0f;
    const FVector s0 = { originW.x, originW.y, originW.z };
    const FVector s1 = { originW.x + dirW.x * reach, originW.y + dirW.y * reach, originW.z + dirW.z * reach };
    FVector wh;
    float t = 2000.0f;
    if (UE2_TraceLine(g_viewActor, s0, s1, &wh)) {
        const float tw = dot(sub(v3(wh.X, wh.Y, wh.Z), originW), dirW);
        if (tw == tw && tw > 40.0f) t = tw;
        else if (tw == tw && tw <= 40.0f) t = 40.0f;
    }
    V3 hit = add(originW, mul(dirW, t));
    if (outHit) *outHit = hit;
    V3 eye = v3(g_bodyEye.X, g_bodyEye.Y, g_bodyEye.Z);
    V3 d = norm(sub(hit, eye));
    outRot.Yaw   = Norm16(ToRot(atan2f(d.y, d.x)));
    outRot.Pitch = Norm16(ToRot(atan2f(d.z, sqrtf(d.x * d.x + d.y * d.y))));
    outRot.Roll  = 0;
    return true;
}

// The aim for this tick. Preferred: shots start at the gun muzzle (we rewrite the weapon's
// FPFireOffset, which the game adds to the eye position) and fly straight down the barrel.
// Fallback: shots from the eye, aimed to cross the barrel line AimConvergence units away.
static bool AimRotation(FRotator& out)
{
    if (Sign_PointActive() && !eRTrig.down) {
        FRotator pr;
        if (Sign_PointAim(pr, nullptr)) { out = pr; return true; }
    } else if (NowSec() < g_sgPointHoldRotUntil && !eRTrig.down) {
        out = g_sgPointLastRot;
        return true;
    }
    V3 F, R, U;
    if (!g_haveEye || !GunAxes(F, R, U)) return false;
    V3 Fw = ToWorldDir(F);
    V3 hand = ToWorldPos(g_hand[1].grip.pos);
    V3 eye = v3(g_bodyEye.X, g_bodyEye.Y, g_bodyEye.Z);

    bool weaponFresh = g_weaponActor && GetTickCount() - g_weaponSeenMs < 300;
    if (g_offFireOffset >= 0 && weaponFresh) {
        float yaw = atan2f(Fw.y, Fw.x), pitch = atan2f(Fw.z, sqrtf(Fw.x * Fw.x + Fw.y * Fw.y));
        out.Yaw = Norm16(ToRot(yaw)); out.Pitch = Norm16(ToRot(pitch)); out.Roll = 0;
        // GetAxes(aim): X forward, Y right, Z up
        V3 X = v3(cosf(pitch) * cosf(yaw), cosf(pitch) * sinf(yaw), sinf(pitch));
        V3 Y = v3(-sinf(yaw), cosf(yaw), 0);
        V3 Z = v3(-sinf(pitch) * cosf(yaw), -sinf(pitch) * sinf(yaw), cosf(pitch));
        V3 muzzle;
        if (!DrawnMuzzle(1, muzzle)) muzzle = add(hand, mul(Fw, MuzzleFwd()));
        V3 d = sub(muzzle, eye);
        FVector* fo = (FVector*)((uint8_t*)g_weaponActor + g_offFireOffset);
        fo->X = dot(d, X); fo->Y = dot(d, Y); fo->Z = dot(d, Z);
        return true;
    }
    V3 target = add(hand, mul(Fw, g_cfg.aimConvergence));
    V3 d = norm(sub(target, eye));
    out.Yaw   = Norm16(ToRot(atan2f(d.y, d.x)));
    out.Pitch = Norm16(ToRot(atan2f(d.z, sqrtf(d.x * d.x + d.y * d.y))));
    out.Roll  = 0;
    return true;
}

// True while the game is scripting the player (rappelling at a mission start, cutscenes, death...).
// Aim and movement overrides would fight the script and can leave the player stuck, so they pause.
// Every state change of the controller and pawn is logged (first 60) so new cases can be added.
static bool ScriptedNow(void* pc)
{
    static void* lastPC = nullptr; static DWORD lastMs = 0; static bool result = false;
    DWORD now = GetTickCount();
    if (pc == lastPC && now - lastMs < 50) return result;      // checked at most ~20 times a second
    lastPC = pc; lastMs = now;
    auto has = [](const char* s, const char* w) {
        for (; *s; ++s) { int i = 0; while (w[i] && s[i] && tolower((unsigned char)s[i]) == w[i]) ++i; if (!w[i]) return true; }
        return false;
    };
    static const char* kScripted[] = { "briefing", "rappel", "repel", "rope", "zip", "script", "cinema", "matinee", "cutscene",
                                       "scene", "interpol", "spectat", "dead", "dying", "gameended", "roundended",
                                       "intro", "sequence", "waitfor", "inactive", "frozen", "incapac" };
    const char* ps = UE2_StateName(pc);
    const char* ws = g_viewActor ? UE2_StateName(g_viewActor) : nullptr;
    static char lastP[64] = "?", lastW[64] = "?"; static int logs = 0;
    if (ps && strncmp(ps, lastP, 63)) { strncpy(lastP, ps, 63); if (logs++ < 60) Log("Player controller state: '%s'", ps); }
    if (ps) { strncpy(g_ctrlState, ps, 63); g_ctrlState[63] = 0; }
    if (ws && strncmp(ws, lastW, 63)) { strncpy(lastW, ws, 63); if (logs++ < 60) Log("Player body state: '%s'", ws); }
    bool s = false;
    for (const char* w : kScripted) if ((ps && has(ps, w)) || (ws && has(ws, w))) { s = true; break; }
    if (s != result) Log(s ? "Game is scripting the player - motion aim/movement paused" : "Player control back - motion aim/movement resumed");
    result = s;
    g_scriptedNow = s;
    return s;
}


static void Spawn_GameTick(void* pc);        // the weapon spawner (end of this file)
static void RlAmmo_GameTick(void* pc);       // the rocket launcher's spare drums (with the weapon spawner)
static void* g_spawnPC = nullptr;           // weapon spawner: the player controller, as of the last game tick
static void* g_spawnWant = nullptr;         // ...without holsters: the gun still to switch to
static void* g_attachWeapon = nullptr;      // a weapon to ask for its third-person model on the next tick
static void* g_attachPawn = nullptr;
static void* g_attachAsked = nullptr;       // ...and the one already asked (once per weapon)

// ---- the game putting you somewhere else in one go: the prologue's scene changes (ACTION_TeleportToPoint sets the pawn
// down at its destination and turns the controller to face the way it does). In VR the view turns with your body yaw,
// not the game's, so you'd arrive facing wherever you faced before - at a wall, with the instructor behind you. Now your
// view is turned with it: you face where the game faces you, whichever way you stand in your room. Noted after each of
// the player's ticks (where that tick left you), checked before the next: more than 400 units in between is the game.
// Outside a scripted scene only a teleport that turned you as well turns your view.
static void*   g_tpPawn = nullptr;
static FVector g_tpLoc = { 0, 0, 0 };
static int     g_tpYaw = 0;
static bool    g_tpHave = false;
static int     g_levelGen = 0;                   // counts level starts (a new level's controller can reuse the old address)
// the prologue's briefing arms (Motion_BriefingArmsShown, below): the one shown in this scene, and those whose scene is over
static char    g_briefCur[24] = "";
static char    g_briefDone[4][24];
static int     g_briefNDone = 0;
static int     g_briefGen = -1;
static char    g_tpBrief[24] = "";               // ...the one shown as of the last tick (a teleport ends its scene)
static void* SpawnPawn(void* pc);
static float WrapPi(float a);
static void Briefing_SceneOver(const char* cls);
static void TeleportNote(void* pc)
{
    int offLoc, offRot;
    g_tpHave = false;
    if (!pc || !UE2_ActorOffsets(offLoc, offRot)) return;
    void* pawn = SpawnPawn(pc);
    if (!pawn || IsBadReadPtr((uint8_t*)pawn + offLoc, 12) || IsBadReadPtr((uint8_t*)pc + offRot, 12)) return;
    g_tpPawn = pawn;
    g_tpLoc = *(FVector*)((uint8_t*)pawn + offLoc);
    g_tpYaw = ((FRotator*)((uint8_t*)pc + offRot))->Yaw & 0xFFFF;
    snprintf(g_tpBrief, sizeof(g_tpBrief), "%s", g_briefGen == g_levelGen ? g_briefCur : "");
    g_tpHave = true;
}
static float HeadRoomYaw()                             // where you face in your room (radians, in the recentred frame)
{
    vr::TrackedDevicePose_t hp = VR_Poses()[vr::k_unTrackedDeviceIndex_Hmd];
    if (!hp.bPoseIsValid) return 0.0f;
    Pose h = ToPose(hp.mDeviceToAbsoluteTracking);
    return atan2f(h.F.y, h.F.x);
}
static void TeleportCheck(void* pc, int offLoc, const FRotator* rot, bool riding)
{
    if (!g_tpHave) return;
    g_tpHave = false;
    void* pawn = SpawnPawn(pc);
    if (!pawn || pawn != g_tpPawn || IsBadReadPtr((uint8_t*)pawn + offLoc, 12)) return;
    FVector loc = *(FVector*)((uint8_t*)pawn + offLoc);
    float dx = loc.X - g_tpLoc.X, dy = loc.Y - g_tpLoc.Y, dz = loc.Z - g_tpLoc.Z;
    float d = sqrtf(dx * dx + dy * dy + dz * dz);
    if (!(d > 400.0f && d < 1.0e6f)) return;
    int yaw = rot->Yaw & 0xFFFF;
    int dyaw = (yaw - g_tpYaw) & 0xFFFF;
    if (dyaw > 0x8000) dyaw = 0x10000 - dyaw;
    bool scripted = ScriptedNow(pc);
    Briefing_SceneOver(g_tpBrief);                     // (the prologue: a new scene - the last one's briefing arms are done)
    static int logs = 0;
    if (riding) {                                      // (onto a gunship, or with it: Ride turns you the game's way)
        if (logs++ < 20) Log("Teleport: the game moved you %.0f units, riding - facing set by the ride", d);
        return;
    }
    if (!scripted && dyaw < 364) {                     // (moved but not turned: your view stays as it is)
        if (logs++ < 20) Log("Teleport: the game moved you %.0f units - facing kept", d);
        return;
    }
    if (!g_bodyYawInit) return;                        // (your body yaw is only used with motion controls active - but
                                                       // turned now, it's right whenever they are, controllers asleep or not)
    float want = (float)(int16_t)yaw * kRotToRad;
    float was = g_bodyYaw;
    g_bodyYaw = WrapPi(want - HeadRoomYaw());
    if (logs++ < 20) Log("Teleport: the game moved you %.0f units and turned you to %.0f deg - your view turned %+.0f deg to face that way",
                         d, want / kDeg, WrapPi(g_bodyYaw - was) / kDeg);
}

// ---- riding a gunship (the Geonosis and Kashyyyk briefings). ACTION_AttachToGunship hangs your pawn on one of the
// BriefingGunship's bones (cloneAttach1), turned by the action's RotationOffset. The game then looks along the pawn's
// rotation plus the controller's RelativeRotation (APlayerController::UpdateRotation, for a pawn on a bone). In VR
// the view turns with your body yaw instead. So you arrived facing whichever way you faced before, the back of the
// troop bay, and the gunship turned under you as it flew. Now, while the game holds you on a bone and is scripting
// you, your body yaw rides with it. Put on it, you face where the game faces you; after that you turn as much as it
// turns. The horizon stays level: its banking and climbing stay its own. A teleport onto it leaves the facing to this.
static void* g_rideBase = nullptr;                    // what your pawn rides (its Base), as of the last tick
static int   g_rideYaw = 0;                           // ...and the pawn's yaw then
static int   g_offBase = -2, g_offAttBone = -2, g_offRelRot = -2;
static void* RideBase(void* pc, void* pawn)
{
    if (g_offBase == -2) {
        auto look = [](const char* n) { int o = UE2_PropOffsetIn("Actor", n); return (o >= 0x30 && o < 0x1000) ? o : -1; };
        g_offBase = look("Base"); g_offAttBone = look("AttachmentBone"); g_offRelRot = look("RelativeRotation");
        if (g_offBase < 0 || g_offAttBone < 0) Log("Riding: Actor.Base / AttachmentBone not found - a gunship ride won't turn your view");
    }
    if (g_offBase < 0 || g_offAttBone < 0 || !pawn || IsBadReadPtr((uint8_t*)pawn + g_offAttBone, 4)) return nullptr;
    void* base = *(void**)((uint8_t*)pawn + g_offBase);
    if (!base || *(int*)((uint8_t*)pawn + g_offAttBone) == 0 || !UE2_IsLive(base)) return nullptr;   // (NAME_None: not on a bone)
    return ScriptedNow(pc) ? base : nullptr;           // (a turret you work turns with your aim: not a ride)
}
static void Ride(void* pc, void* pawn, void* base, int offRot)
{
    if (!base) {
        if (g_rideBase) { g_rideBase = nullptr; Log("Riding: off the ride - your view turns only with you again"); }
        return;
    }
    if (!g_bodyYawInit || IsBadReadPtr((uint8_t*)pawn + offRot, 12)) return;
    int yaw = ((FRotator*)((uint8_t*)pawn + offRot))->Yaw;
    if (base != g_rideBase) {                          // just put on it: face the way the game faces you
        int rel = (g_offRelRot > 0 && !IsBadReadPtr((uint8_t*)pc + g_offRelRot, 12)) ? ((FRotator*)((uint8_t*)pc + g_offRelRot))->Yaw : 0;
        float want = (float)(int16_t)((yaw + rel) & 0xFFFF) * kRotToRad;
        float was = g_bodyYaw;
        g_bodyYaw = WrapPi(want - HeadRoomYaw());
        g_rideBase = base; g_rideYaw = yaw;
        char cn[64] = "?"; UE2_ClassName(base, cn, sizeof(cn));
        Log("Riding: the game put you on the %s facing %.0f deg - your view turned %+.0f deg to face that way, and turns with it",
            cn, want / kDeg, WrapPi(g_bodyYaw - was) / kDeg);
        return;
    }
    int d = (int16_t)((yaw - g_rideYaw) & 0xFFFF);     // (it only reaches the pawn's rotation when the gunship updates
    g_rideYaw = yaw;                                   // its bones: a late first update turns you the rest of the way)
    if (d) g_bodyYaw = WrapPi(g_bodyYaw + (float)d * kRotToRad);
}

void Motion_PlayerTickPre(void* pc, float dt)
{
    if (!(dt > 0.0f && dt < 0.5f)) dt = 0.016f;
    int offLoc, offRot;
    g_tickSeen = true; g_lastTickMs = GetTickCount();
    if (g_attachWeapon) {                   // asked for while drawing: spawning an actor mid-frame isn't safe
        void* wpn = g_attachWeapon; void* pawn = g_attachPawn;
        g_attachWeapon = g_attachPawn = nullptr;
        if (wpn != g_weaponActor || !UE2_IsLive(wpn) || !UE2_IsLive(pawn)) g_attachAsked = nullptr;   // try again later
        else {
            struct { void* p; uint8_t pad[32]; } parms = {}; parms.p = pawn;
            bool ok = UE2_CallFunction(wpn, "AttachToPawn", &parms);
            char cn[80] = ""; UE2_ClassName(wpn, cn, sizeof(cn));
            Log("Weapon '%s' had no third-person model - asked the game to attach one (%s)", cn, ok ? "called AttachToPawn" : "AttachToPawn not found");
        }
    }
    Spawn_GameTick(pc);
    LeftFlash_GameTick();                             // dual pistols: the left pistol's done flashes let go (or taken away)
    RlAmmo_GameTick(pc);                              // the rocket launcher holding its spare drums (RocketSpareDrums)
    Scav_GameTick(pc);                                // a scavenger droid on your face / in your hand (lets go of it when off)
    if (!g_cfg.motionControls || !VR_Ready() || !UE2_ActorOffsets(offLoc, offRot)) return;

    FRotator* rot = (FRotator*)((uint8_t*)pc + offRot);
    UE2_LearnClassClass(pc);
    if (pc != g_lastPC || !g_bodyYawInit) {           // new level / new controller: start facing where the game faces
        g_lastPC = pc;
        g_steerAimSet = nullptr;                          // (the full body's legs: the old level's pawn is gone...
        SteerSpeed(nullptr, 0.0f);                        // ...its speed put back if it's there, as its class has it)
        g_bodyYaw = (float)(int16_t)(rot->Yaw & 0xFFFF) * kRotToRad;
        g_bodyYawInit = true;
        ++g_levelGen;
        g_rideBase = nullptr;                             // (a new level's gunship can land at the old one's address)
        Log("Motion controls: body facing initialised (yaw %.0f)", g_bodyYaw / kDeg);
        {   // the map: an actor's Outer is the map package (or, in some builds, the level inside it)
            auto outer = [](void* o) -> void* { return (o && !IsBadReadPtr((uint8_t*)o + 0x18, 4)) ? *(void**)((uint8_t*)o + 0x18) : nullptr; };
            void* o = outer(pc);
            const char* nm = UE2_ObjName(o);
            if (nm && _stricmp(nm, "myLevel") == 0) { o = outer(o); nm = UE2_ObjName(o); }
            snprintf(g_mapName, sizeof(g_mapName), "%s", nm ? nm : "?");
            Log("Level: %s", g_mapName);
        }
        Reload_Reset();
        Holster_Reset();
        Grenade_Reset();
        if (Scav_Phase() != 0) ScRelinquish();           // (a new controller: the droid we had belongs to the old one)
        // The guns' model data (vertex lists) belong to packages that a level change may unload and load again
        // somewhere else: look them up afresh (the measurements made from them stay).
        for (int i = 0; i < g_numWcfg; ++i) {
            WeaponCfg& w = g_wcfg[i];
            w.sm = nullptr; w.verts = nullptr; w.nVerts = 0; w.vStride = 0; w.vertsTried = false; w.bboxTried = false;
            w.handleTried = false; w.muzzleTried = false;
        }
    }
    if (!g_axesTried && !VR_InScreenMode()) {          // (in a level, not the menu's: as when the HUD was what started it)
        g_axesTried = true;
        if (UE2_FindInputAxes(g_offBaseY, g_offStrafe)) Log("Motion controls: analog movement (aBaseY +0x%X, aStrafe +0x%X)", g_offBaseY, g_offStrafe);
        else { g_offBaseY = g_offStrafe = -1; Log("Motion controls: analog axes not found - using W/A/S/D for movement"); }
        g_offFireOffset = UE2_PropOffset("FPFireOffset");
        g_offReticle    = UE2_PropOffsetIn("Weapon", "Reticle");
        if (g_offReticle < 0) g_offReticle = UE2_PropOffset("Reticle");
        g_offTargetType = UE2_PropOffsetIn("PlayerController", "TargetType");
        Log(g_offFireOffset >= 0 ? "Motion controls: shots will leave from the gun muzzle"
                                 : "Motion controls: fire origin not adjustable - shots leave from the eye, aimed at the barrel line");
    }
    void* pawnNow = SpawnPawn(pc);
    void* rideOn = RideBase(pc, pawnNow);
    TeleportCheck(pc, offLoc, rot, rideOn != nullptr); // the game moved you somewhere else since the last tick?
    Ride(pc, pawnNow, rideOn, offRot);                 // ...or holds you on a gunship's bone
    Turret_Visibility(pc);                             // (on a turret: shown or not, whichever way this tick goes)
    if (!Motion_Active() || VR_InScreenMode() || g_calib) return;
    bool scriptedTick = ScriptedNow(pc);
    Turret_Tick(pc, dt, scriptedTick);                 // on a turret: its gun turned to your hands
    if (scriptedTick) return;                          // rappel / cutscene: let the game drive the player
    Reload_GameTick();
    Smg_GameTick();
    Sg_GameTick();
    Cc_GameTick();
    Bc_GameTick();
    BcCharge_GameTick();
    Rl_GameTick();
    Holster_GameTick();
    Grenade_GameTick();

    FRotator aim;
    if (!Turret_Active() && AimRotation(aim)) *rot = aim;   // (on a turret the game looks along its gun)
    if (g_offBaseY >= 0 && Turret_Active()) {          // on a turret: no walking (a rail gun's run is Turret_Tick's)
        *(float*)((uint8_t*)pc + g_offBaseY)  = 0.0f;
        *(float*)((uint8_t*)pc + g_offStrafe) = 0.0f;
    } else if (g_offBaseY >= 0 && (g_moveX != 0.0f || g_moveY != 0.0f)) {
        // Same scale the keyboard bindings produce ("Axis aBaseY Speed=+1200", applied per second).
        // Full axis value; the game's own acceleration and speed limits cap the actual speed.
        *(float*)((uint8_t*)pc + g_offBaseY)  = g_moveY * 1200.0f * g_cfg.moveSpeed;
        *(float*)((uint8_t*)pc + g_offStrafe) = g_moveX * 1200.0f * g_cfg.moveSpeed;
    }
}

// Crosshair colour from the game's target type (PlayerController.TargetType, ETargetType).
static uint32_t TargetColor(uint8_t t)
{
    switch (t) {
    case 7: case 11:          return 0xF0FF3030;       // enemy / engaged enemy: red
    case 1:                   return 0xE040FF60;       // squadmate: green
    case 2: case 3:           return 0xF0FFD030;       // injured squadmate: amber
    case 4: case 5: case 6: case 8: case 9: case 10: case 12:
                              return 0xE030E0FF;       // marker, pickup, panel, turret: cyan
    default:                  return 0xE0D8F0FF;       // default: pale blue-white
    }
}

// Crosshair on the gun: the game traces from the eye along the barrel direction; the shot leaves the muzzle along that
// same direction, so it lands on the barrel line, as deep as what the trace found (AimDepth).
// Crosshair off: none at all - the game's own (in the middle of your view) stays hidden while HideGameCrosshair is on.
static void UpdateCrosshair(void* pc)
{
    FVector none = { 0, 0, 0 };
    V3 F, R, U;
    if (!g_haveEye || !GunAxes(F, R, U)) { VR_SetReticle(false, none, 0); return; }
    if (!Holster_GunOut() || g_scriptedNow) VR_SetReticle(false, none, 0);   // the gun is in its holster (game's stays hidden too),
                                                          // or the game is scripting you - a cutscene, a briefing: no crosshair
    else {
    V3 Fw = ToWorldDir(F);
    V3 muzzle;
    if (!DrawnMuzzle(1, muzzle)) muzzle = add(ToWorldPos(g_hand[1].grip.pos), mul(Fw, MuzzleFwd()));
    float t = AimDepth(pc, muzzle, Fw);
    g_aimDist = t;                                       // (the sniper scope converges on it)
    V3 p = add(muzzle, mul(Fw, t));
    FVector pos = { p.x, p.y, p.z };

    uint32_t col = g_offTargetType >= 0 ? TargetColor(*((uint8_t*)pc + g_offTargetType)) : TargetColor(0);
    // the rocket launcher's lock-on: the ring the game draws round the middle of your view, round this crosshair instead
    // (with the crosshair off, the ring alone - round where the gun points)
    float ring = 0.0f; uint32_t ringCol = 0; bool locking = false;
    if (g_weaponActor && GetTickCount() - g_weaponSeenMs < 300 && RlLockRing(g_weaponActor, col, ring, ringCol, &locking)) VR_SetReticleLock(ring, ringCol);
    else VR_SetReticleLock(0.0f, 0);
    bool lockRing = ring > 0.0f && locking && g_cfg.hideGameCrosshair;
    VR_SetReticle((g_cfg.crosshair || lockRing) && !(Scope_Engaged() && Scope_HaveImage()), pos, col,   // through the scope:
                  !g_cfg.crosshair);                                                                       //  its reticle instead
    }
    // The game's own crosshair - in the middle of your view, where your head points, not the gun - is hidden whether or
    // not ours is drawn (HideGameCrosshair): Crosshair off is then no crosshair at all. (It used to come back with ours
    // off.) HideGameCrosshair off puts the weapon's own back at once.
    // Remember the weapon's crosshair textures so the HUD draw hook can skip them.
    bool weaponFresh = g_weaponActor && GetTickCount() - g_weaponSeenMs < 300;
    void* was[2] = { g_hideMat[0], g_hideMat[1] };
    struct GenBump { void** w; ~GenBump() { if (w[0] != g_hideMat[0] || w[1] != g_hideMat[1]) ++g_hideGen; } } bump = { was };
    g_hideMat[0] = g_hideMat[1] = nullptr;
    if (weaponFresh) {
        int offs[2] = { g_offReticle, -1 };              // (the rocket launcher's lock-on ring: below)
        static void* origW[8]; static void* origM[8][2]; static int nOrig = 0; static unsigned gen = 0;
        if (gen != UE2_ObjectsGen()) { gen = UE2_ObjectsGen(); nOrig = 0; }
        int k = 0;
        for (; k < nOrig; ++k) if (origW[k] == g_weaponActor) break;
        if (k == nOrig && g_cfg.hideGameCrosshair && nOrig < 8) { origW[nOrig] = g_weaponActor; origM[nOrig][0] = origM[nOrig][1] = nullptr; ++nOrig; }
        for (int i = 0; i < 2; ++i) {
            if (offs[i] < 0) continue;
            void** slot = (void**)((uint8_t*)g_weaponActor + offs[i]);
            void* m = *slot;
            if (!g_cfg.hideGameCrosshair) {              // the game's back: the reticle the weapon had, put back on it
                if (!m && k < nOrig && origM[k][i] && UE2_IsLive(origM[k][i])) {
                    *slot = origM[k][i];
                    Log("Weapon %s put back - the game's own crosshair shows again", i ? "lock-on ring" : "reticle");
                } else if (!m && !i) {                   // (v163: a gun from a savegame made with it taken off - the save keeps
                    static void* asked = nullptr; static unsigned askedGen = 0;   //  that: the one its class has. Once a gun)
                    if (asked != g_weaponActor || askedGen != gen) {
                        asked = g_weaponActor; askedGen = gen;
                        void* def = UE2_IsLive(g_weaponActor) ? UE2_DefaultObject(*(void**)((uint8_t*)g_weaponActor + 0x24)) : nullptr;
                        void* t = def && !IsBadReadPtr((uint8_t*)def + offs[i], 4) ? *(void**)((uint8_t*)def + offs[i]) : nullptr;
                        if (t && UE2_IsLive(t)) { *slot = t; Log("Weapon reticle put back from its class (the savegame had it off)"); }
                    }
                }
                if (k < nOrig) origM[k][i] = nullptr;
                continue;
            }
            // Remember the texture, then clear the weapon's reticle so the game has no crosshair to draw.
            if (m && !IsBadReadPtr(m, 0x30)) {
                char cls[64] = "";
                if (!UE2_ClassName(m, cls, sizeof(cls))) continue;
                static void* logged[2];
                if (logged[i] != m) { logged[i] = m; Log("Weapon %s texture: %s (%p) - removed from the game's HUD", i ? "lock-on ring" : "reticle", cls, m); }
                if (k < 8) origM[k][i] = m;
                *slot = nullptr;
            }
            if (k < 8) g_hideMat[i] = origM[k][i];
        }
    }
    // The rocket launcher's lock-on ring (RocketLauncher.LockReticle - only that gun has one): the helmet draws it round
    // the middle of your view whenever the launcher is your pawn's weapon - whether or not its gun was drawn just now -
    // at twice its size until you lock on, whatever you aim at. It stays on the gun (the helmet draws it without checking
    // it's there) and is skipped as it's drawn; ours is round the gun's crosshair (above).
    if (g_cfg.hideGameCrosshair) {
        void* pw = PawnWeapon();
        int off = (pw && RlIsLauncher(pw)) ? RlLockReticleOff() : -1;
        void* m = off > 0 ? *(void**)((uint8_t*)pw + off) : nullptr;
        if (m && UE2_IsLive(m)) {
            static void* logged = nullptr;
            if (logged != m) {
                char cls[64] = ""; UE2_ClassName(m, cls, sizeof(cls));
                logged = m; Log("Weapon lock-on ring texture: %s (%p) - removed from the middle of your view", cls, m);
            }
            g_hideMat[1] = m;
        }
    }
}

// Called by the HUD icon/tile draw hooks: true = don't draw (the game's head-centred crosshair).
// Diagnostics: if nothing was hidden yet, list the HUD textures being drawn (to find the crosshair).
static bool  g_hidAny = false;
static DWORD g_diagStart = 0;
void Motion_NoteHudMaterial(void* mat, float a, float b, float c, float d)
{
    // Sniper out and its HUD reticle not hidden yet: list what the HUD draws (once), to find it
    if (mat && !g_hudHit0 && g_weaponName[0] && strstr(g_weaponName, "DC17mSniper") && Motion_Active() && !VR_InScreenMode()) {
        static void* seen[40]; static int n = 0; static DWORD since = 0;
        if (!since) since = GetTickCount();
        if (GetTickCount() - since > 1500 && n < 40) {
            bool known = false;
            for (int i = 0; i < n; ++i) if (seen[i] == mat) { known = true; break; }
            if (!known) {
                seen[n++] = mat;
                char full[160] = "";
                UE2_ClassName(mat, full, sizeof(full));
                Log("HUD (sniper out) draws %s %p  params %.1f %.1f %.1f %.1f  [helmet reticle %p]", full, mat, a, b, c, d, g_hudReticle[0]);
            }
        }
    }
    if (g_hidAny || !mat || !Motion_Active() || VR_InScreenMode()) return;
    DWORD now = GetTickCount();
    if (!g_diagStart) g_diagStart = now;
    if (now - g_diagStart < 5000 || now - g_diagStart > 8000) return;   // snapshot 5-8 s into gameplay
    static void* seen[48]; static int n = 0;
    for (int i = 0; i < n; ++i) if (seen[i] == mat) return;
    if (n >= 48) return;
    seen[n++] = mat;
    char full[160] = "";
    UE2_ClassName(mat, full, sizeof(full));
    Log("HUD draws %s %p  params %.1f %.1f %.1f %.1f", full, mat, a, b, c, d);
}

// The helmet HUD (UHelmet::DrawHUD) draws some crosshairs of its own instead of the weapon's Reticle: the
// sniper's (unzoomed) reticle and recharge ring, the Trandoshan roll reticle. Read from the helmet each draw.
void Motion_NoteHelmet(void* helmet)
{
    static int off[3] = { -2, -2, -2 };
    static const char* const nm[3] = { "TexSniperNonZoomReticle", "TexSniperRecharge", "TexTrandoRollReticle" };
    if (off[0] == -2)
        for (int i = 0; i < 3; ++i) {
            off[i] = UE2_PropOffsetIn("Helmet", nm[i]);
            if (off[i] < 0x28 || off[i] > 0x4000) off[i] = UE2_PropOffset(nm[i]);      // (by name alone)
            if (off[i] < 0x28 || off[i] > 0x4000) off[i] = -1;
        }
    void* v[3] = { nullptr, nullptr, nullptr };
    if (g_cfg.hideGameCrosshair && helmet && Motion_Active())
        for (int i = 0; i < 3; ++i)
            if (off[i] > 0 && !IsBadReadPtr((uint8_t*)helmet + off[i], 4)) v[i] = *(void**)((uint8_t*)helmet + off[i]);
    if (memcmp(v, g_hudReticle, sizeof(v)) != 0) {
        static int logs = 0;
        for (int i = 0; i < 3; ++i)
            if (v[i] != g_hudReticle[i] && v[i] && logs++ < 6) Log("Helmet %s (%p) - hidden like the weapon's crosshair", nm[i], v[i]);
        memcpy(g_hudReticle, v, sizeof(v));
        ++g_hideGen;
    }
}

bool Motion_HideMaterial(void* mat)
{
    if (!mat || !Motion_Active() || VR_InScreenMode()) return false;
    if (g_cfg.fixVisorIcons) {
        // Never treat visor squad-command / marker icon sheets as a weapon crosshair
        static void* safeMat[32]; static bool safeHit[32]; static unsigned safeGen = 0;
        if (safeGen != UE2_ObjectsGen()) { safeGen = UE2_ObjectsGen(); memset(safeMat, 0, sizeof(safeMat)); }
        size_t s = ((uintptr_t)mat >> 4) & 31;
        if (safeMat[s] != mat) {
            safeMat[s] = mat; safeHit[s] = false;
            const char* nm = UE2_ObjName(mat);
            if (nm && (strstr(nm, "VisorIcons") || strstr(nm, "MarkerArrows") || strstr(nm, "HUD_Use")))
                safeHit[s] = true;
        }
        if (safeHit[s]) return false;
    }
    if (!IsHiddenTex(mat)) {
        // Wrapper materials (FinalBlend, Shader, TexRotator...) hold the crosshair texture inside:
        // look for a pointer to it in the first bytes of the material (cached per material).
        static void* cacheMat[64]; static bool cacheHit[64]; static unsigned cacheGen[64];
        size_t slot = ((uintptr_t)mat >> 4) & 63;
        if (cacheMat[slot] != mat || cacheGen[slot] != g_hideGen) {
            cacheMat[slot] = mat; cacheGen[slot] = g_hideGen; cacheHit[slot] = false;
            bool any = g_hideMat[0] || g_hideMat[1] || g_hudReticle[0] || g_hudReticle[1] || g_hudReticle[2];
            if (any && !IsBadReadPtr(mat, 0xA0))
                for (int o = 0x28; o < 0xA0; o += 4) {
                    void* p = *(void**)((uint8_t*)mat + o);
                    if (IsHiddenTex(p)) { cacheHit[slot] = true; break; }
                }
        }
        if (!cacheHit[slot]) return false;
    }
    static bool logged = false;
    if (!logged) { logged = true; Log("Game crosshair hidden (drawn on the gun instead)"); }
    static bool loggedHud[3];
    for (int i = 0; i < 3; ++i)
        if (g_hudReticle[i] && !loggedHud[i]) {
            bool direct = mat == g_hudReticle[i];
            bool wrapped = false;
            if (!direct && !IsBadReadPtr(mat, 0xA0))
                for (int o = 0x28; o < 0xA0; o += 4) if (*(void**)((uint8_t*)mat + o) == g_hudReticle[i]) { wrapped = true; break; }
            if (direct || wrapped) {
                loggedHud[i] = true;
                static const char* const what[3] = { "sniper reticle", "sniper recharge ring", "Trandoshan roll reticle" };
                Log("Helmet HUD: the game's %s hidden", what[i]);
                if (i == 0) g_hudHit0 = true;
            }
        }
    g_hidAny = true;
    return true;
}

// What the left pistol points at, as the game sees it: CTPlayer.SelectTargetType() (the native the
// game runs ten times a second along your aim) called with the aim briefly down the left barrel.
// It also records what it found on the controller (Target, TargetMarker, cached hit...), which
// steers squad orders and the HUD, so all of that is put back exactly as it was.
static uint8_t LeftTargetType(void* pc)
{
    static DWORD next = 0; static uint8_t cached = 0;
    static int offs[12]; static int nOffs = -1; static bool missing = false;
    if (missing || GetTickCount() < next) return cached;
    next = GetTickCount() + 100;
    if (nOffs < 0) {
        static const char* f[][2] = { { "Controller", "Target" }, { "Controller", "Enemy" }, { "PlayerController", "TargetMarker" },
                                      { "PlayerController", "OldTargetMarker" }, { "PlayerController", "TargetDuration" },
                                      { "CTPlayer", "HitNormal" }, { "CTPlayer", "HitLocation" }, { "CTPlayer", "DistToTarget" },
                                      { "CTPlayer", "TargetLastUpdated" } };
        nOffs = 0;
        for (auto& x : f) { int o = UE2_PropOffsetIn(x[0], x[1]); if (o >= 0x28 && o < 0x2000) offs[nOffs++] = o; }
        Log("Dual pistols: left crosshair uses the game's target check (%d of 9 controller fields protected)", nOffs);
    }
    uint8_t saved[12][12];
    for (int i = 0; i < nOffs; ++i) memcpy(saved[i], (uint8_t*)pc + offs[i], 12);
    uint8_t savedType = g_offTargetType >= 0 ? *((uint8_t*)pc + g_offTargetType) : 0;
    struct { uint8_t ret; uint8_t pad[63]; } parms = {};
    bool ok = UE2_CallFunction(pc, "SelectTargetType", &parms);
    for (int i = nOffs - 1; i >= 0; --i) memcpy((uint8_t*)pc + offs[i], saved[i], 12);
    if (g_offTargetType >= 0) *((uint8_t*)pc + g_offTargetType) = savedType;
    if (!ok) { missing = true; Log("Dual pistols: SelectTargetType not found - left crosshair stays white"); return cached = 0; }
    return cached = parms.ret;
}

// The left pistol's crosshair (or the free-hand point-to-command dot while Y + grip is held).
static void UpdateLeftCrosshair(void* pc, int offRot)
{
    FVector none = { 0, 0, 0 };
    if (Sign_PointActive() && g_haveEye && !g_scriptedNow) {
        FRotator pr; V3 hit;
        if (Sign_PointAim(pr, &hit)) {
            const uint8_t tt = (g_offTargetType >= 0 && pc && UE2_IsLive(pc)) ? *((uint8_t*)pc + g_offTargetType) : 0;
            const bool locked = (tt == 4 || tt == 5);
            const double now = NowSec();
            if (locked) {
                g_sgPointLastLockAt = now;
                g_sgPointLastRot = pr;
                g_sgPointLastTT = tt;
                if (!g_sgPointLocked && now - g_sgPointLastTickBuzz >= 0.20) {
                    g_sgPointLastTickBuzz = now;
                    Buzz(0, 1500, 0.025);
                }
            }
            g_sgPointLocked = locked;
            FVector pos = { hit.x, hit.y, hit.z };
            VR_SetReticle2(true, pos, locked ? 0xF030F0FF : 0xB8D8F0FF);
        } else {
            VR_SetReticle2(false, none, 0);
        }
        return;
    }
    V3 F, R, U;                                             // (down the left pistol's barrel, as it's turned in your hand)
    if (!g_cfg.crosshair || !g_haveEye || !DualActive() || g_scriptedNow || !LeftAimAxes(F, R, U)) { VR_SetReticle2(false, none, 0); return; }
    V3 Fw = ToWorldDir(F);
    V3 muzzle;
    if (!DrawnMuzzle(0, muzzle)) muzzle = add(ToWorldPos(g_hand[0].grip.pos), mul(Fw, MuzzleFwd()));
    FRotator* r = (FRotator*)((uint8_t*)pc + offRot);
    FRotator save = *r;
    r->Yaw = Norm16(ToRot(atan2f(Fw.y, Fw.x)));
    r->Pitch = Norm16(ToRot(atan2f(Fw.z, sqrtf(Fw.x * Fw.x + Fw.y * Fw.y))));
    r->Roll = 0;
    float t = AimDepth(pc, muzzle, Fw);
    uint8_t type = LeftTargetType(pc);                      // still aimed down the left barrel
    *r = save;
    V3 p = add(muzzle, mul(Fw, t));
    FVector pos = { p.x, p.y, p.z };
    VR_SetReticle2(true, pos, TargetColor(type));
}

// ---- the full body's legs while you walk with the stick. The game turns your pawn for its walking and running legs
// (it has no sidestep animations; APawn::UpdateMovementAnimation): it faces the way it moves when that's within 60
// degrees of the way it's told to face (Pawn.DesiredRotation - set from your gun's aim each tick), away from it with
// the backward walk when that's within 60 degrees of straight back, and otherwise turns round to face the way it moves.
// So walking back with the gun held off to one side, or pointed down, turned the body right round under you - and back
// as you crossed those lines. With the body on, its DesiredRotation is put on the way you walk instead, or straight
// away from it once you walk more backwards than sideways: the game then plays its forward or backward legs facing
// within a quarter turn of where you look, and they never swing round (ue2.cpp's DrawBody draws the legs that way and
// turns the chest back towards where you look). Your aim, your shots and where you move go by the controller's
// rotation, which stays your gun's.
static bool   g_steerOn = false;          // the pawn's DesiredRotation was put on your walking this tick
static bool   g_steerBack = false;        // walking more backwards than sideways (between 80 and 100 degrees: as it was)
static double g_steerHold = 0.0;          // kept a moment after you let go of the stick (while it slows to a stop)
static float  g_steerYawW = 0.0f;         // that way (world yaw, radians): the legs face it
static void* SpawnPawn(void* pc);
static bool SamePawn(void* p, void* cls)  // (still that object - not freed, its memory not holding something else)
{
    return p && UE2_IsLive(p) && !IsBadReadPtr((uint8_t*)p + 0x24, 4) && *(void**)((uint8_t*)p + 0x24) == cls;
}
// The game picks the legs' walk by the way it moves against DesiredRotation only with the pawn's own turning and
// aiming both on (bEnableTurn, bEnableAim - the commando's, normally); with its turning on and its aiming off it always
// runs forwards, turned to the way it moves. So while it's steered, its aiming is on too (put back as it was after).
static void SteerAim(void* pawn, bool on)
{
    static int offT = -2, offA = -2; static uint32_t mT = 0, mA = 0;
    if (offT == -2) {
        if (!UE2_BoolProp("Pawn", "bEnableTurn", offT, mT)) offT = -1;
        if (!UE2_BoolProp("Pawn", "bEnableAim", offA, mA)) offA = -1;
    }
    static void* setClass = nullptr;
    if (g_steerAimSet && (!on || g_steerAimSet != pawn)) {                 // (put back)
        if (offA > 0 && SamePawn(g_steerAimSet, setClass) && !IsBadWritePtr((uint8_t*)g_steerAimSet + offA, 4)) *(uint32_t*)((uint8_t*)g_steerAimSet + offA) &= ~mA;
        g_steerAimSet = nullptr;
    }
    if (!on || !pawn || offT < 0 || offA < 0 || IsBadWritePtr((uint8_t*)pawn + offA, 4)) return;
    uint32_t* t = (uint32_t*)((uint8_t*)pawn + offT); uint32_t* a = (uint32_t*)((uint8_t*)pawn + offA);
    static int logs = 0;
    if (logs++ < 1) Log("Full body: the pawn's own turning is %s, its aiming %s", (*t & mT) ? "on" : "off", (*a & mA) ? "on" : "off - turned on while you walk (or its legs would always run forwards)");
    if ((*t & mT) && !(*a & mA)) { *a |= mA; g_steerAimSet = pawn; setClass = *(void**)((uint8_t*)pawn + 0x24); }
}
// Walking backwards is the game's slower backpedal: APawn::SpeedFactor scales the part of the push that's backwards from
// the way the pawn faces by its BackSpeedRatio (the player commando's class has 0.8; Pawn's own default is 0.6). The game backpedals beyond 120 degrees from where
// it's aimed (nearer, it turns to face the way it moves, at full speed); steered, the pawn faces away from the way you
// walk from 100 degrees (from 80 once it's walking backwards). So while it's steered, its BackSpeedRatio is full speed up
// to 110 degrees from where you look, going over to its own by 130 - the game's backpedal, from where you look, the same
// whichever way it was walking - and its own again after (the class's: Default.BackSpeedRatio).
static void SteerSpeed(void* pawn, float a)         // a: how far from where you look you walk (radians); no pawn: put back
{
    static int off = -2;
    if (off == -2) {
        off = UE2_PropOffsetIn("Pawn", "BackSpeedRatio");
        if (off != 0x554) {                              // (where engine.dll's SpeedFactor reads it)
            Log("Full body: Pawn.BackSpeedRatio %s+0x%X, not where the game reads it - walking backwards stays the game's speed", off < 0 ? "not found " : "at ", off < 0 ? 0 : off);
            off = -1;
        }
    }
    if (off < 0) return;
    auto own = [&](void* p, float& d) -> bool {          // the class's own BackSpeedRatio
        void* def = UE2_DefaultObject(*(void**)((uint8_t*)p + 0x24));
        if (!def || IsBadReadPtr((uint8_t*)def + off, 4)) return false;
        d = *(float*)((uint8_t*)def + off);
        return d > 0.05f && d < 1.0f;                     // (1 or more: nothing to do)
    };
    if (g_steerSpdPawn && g_steerSpdPawn != pawn) {      // (put back)
        float d;
        if (SamePawn(g_steerSpdPawn, g_steerSpdClass) && own(g_steerSpdPawn, d) && !IsBadWritePtr((uint8_t*)g_steerSpdPawn + off, 4))
            *(float*)((uint8_t*)g_steerSpdPawn + off) = d;
        g_steerSpdPawn = nullptr;
    }
    float d;
    if (!pawn || IsBadWritePtr((uint8_t*)pawn + off, 4) || !own(pawn, d)) return;
    float t = (a - 110.0f * kDeg) / (20.0f * kDeg);
    t = t < 0.0f ? 0.0f : t > 1.0f ? 1.0f : t * t * (3.0f - 2.0f * t);
    *(float*)((uint8_t*)pawn + off) = 1.0f + (d - 1.0f) * t;
    if (g_steerSpdPawn != pawn) {
        g_steerSpdPawn = pawn; g_steerSpdClass = *(void**)((uint8_t*)pawn + 0x24);
        static int logs = 0;
        if (logs++ < 1) Log("Full body: walking backwards is the game's backpedal (%.2f of the speed) from 120 degrees off where you look; nearer, full speed", d);
    }
}
static void SteerRelease() { SteerAim(nullptr, false); SteerSpeed(nullptr, 0.0f); }
static void BodySteer(void* pc)
{
    bool was = g_steerOn;
    g_steerOn = false;
    static int off = -2;
    if (off == -2) {
        off = UE2_PropOffsetIn("Actor", "DesiredRotation");
        if (off < 0x28 || off > 0x2000) off = -1;
        Log("Full body: Actor.DesiredRotation %s", off > 0 ? "found - its legs follow the way you walk" : "NOT found - its legs face the way the game turns them");
    }
    void* pawn = (off > 0 && g_cfg.showBody && !ScriptedNow(pc) && (!g_ctrlState[0] || strstr(g_ctrlState, "Walking"))) ? SpawnPawn(pc) : nullptr;
    if (!pawn || IsBadWritePtr((uint8_t*)pawn + off, sizeof(FRotator))) { g_steerHold = 0.0; SteerRelease(); return; }
    double now = NowSec();
    if (g_moveOn) {
        float a = fabsf(g_moveStick);                                       // (from where you look)
        if (!was) g_steerBack = a > 90.0f * kDeg;                           // (setting off: whichever it's nearer)
        else if (!g_steerBack && a > 100.0f * kDeg) g_steerBack = true;
        else if (g_steerBack && a < 80.0f * kDeg) g_steerBack = false;
        g_steerYawW = g_moveWorldYaw + (g_steerBack ? kPi : 0.0f);
        g_steerHold = now + 0.6;
        SteerSpeed(pawn, a);
    } else if (now > g_steerHold) { SteerRelease(); return; }
    FRotator* dr = (FRotator*)((uint8_t*)pawn + off);
    dr->Pitch = 0; dr->Yaw = Norm16(ToRot(g_steerYawW)); dr->Roll = 0;
    SteerAim(pawn, true);
    g_steerOn = true;
    static int logs = 0; static bool lastBack = false;
    if (g_moveOn && (logs == 0 || (lastBack != g_steerBack && logs < 6))) {
        ++logs; lastBack = g_steerBack;
        Log("Full body: walking %s - its legs %s", g_steerBack ? "backwards" : "forwards or sideways",
            g_steerBack ? "face away from the way you walk (the game's backward walk)" : "face the way you walk");
    }
}
bool  Motion_BodySteered() { return g_steerOn; }
// The way the legs face (world yaw), as of now: the stick's way from this frame's input - so a snap turn while you walk
// doesn't leave them a frame behind - forwards or backwards as the next tick will have it (BodySteer's lines, from
// this stick), or, let go of the stick as it slows, the way it was walking.
float Motion_BodySteerYaw()
{
    if (!g_moveOn) return g_steerYawW;
    float a = fabsf(g_moveStick);
    bool back = g_steerBack;
    if (!back && a > 100.0f * kDeg) back = true;
    else if (back && a < 80.0f * kDeg) back = false;
    return g_moveRoomYaw + g_bodyYaw + (back ? kPi : 0.0f);
}
// Your first shots, logged against the gun you see (Motion_ShotSpawned, below): kShotLogs in all, three of each gun's.
void UE2_ShotWatch(void* pawn);
static const int kShotLogs = 12;
static int  g_shotLogs = 0;
static bool g_leftFiring = false;                    // the second pistol's shot, fired by RCVR: its muzzle, not the gun hand's
static void ShotLookFollow();
static void PlayerTickPost(void* pc)
{
    int offLoc, offRot;
    if (!Motion_Active() || VR_InScreenMode() || g_calib || !UE2_ActorOffsets(offLoc, offRot)) {
        FVector none = { 0, 0, 0 }; VR_SetReticle(false, none, 0); VR_SetReticle2(false, none, 0);
        g_steerOn = false; g_steerHold = 0.0; SteerRelease(); return;
    }
    FRotator aim;
    bool turret = Turret_Active();
    if (!ScriptedNow(pc) && !turret && AimRotation(aim)) *(FRotator*)((uint8_t*)pc + offRot) = aim;
    UE2_ShotWatch(!turret ? g_viewActor : nullptr);   // (your shots: kept hidden until out of the barrel, the first ones
                                                       //  logged; your gun's muzzle flash: put at its muzzle as it's spawned)
    ShotLookFollow();
    BodySteer(pc);
    Turret_AfterGameTick();
    if (turret) Turret_Crosshair(pc);                  // (the crosshair where the turret's shots go)
    else UpdateCrosshair(pc);
    UpdateLeftCrosshair(pc, offRot);
}
void Motion_PlayerTickPost(void* pc)
{
    PlayerTickPost(pc);
    if (g_cfg.motionControls && VR_Ready()) TeleportNote(pc);   // (where this tick left you)
}

// Gun pose in world space (axes + grip point), with the per-weapon calibration applied.
static bool GunHandle(WeaponCfg* w, float& a, float& u);
// (g_gameDS is defined with the melee code above)
// hand 1 = the gun hand (the game's weapon); hand 0 = the second pistol when dual wielding, held the
// same way in the other hand (the calibration's sideways offset, yaw and roll mirrored).
// The gun's own trims (calibration), turning the hand's axes into the gun's.
static void TrimAxes(const WeaponCfg* w, float ms, V3& F, V3& R, V3& U)
{
    if (w->yaw)   { F = RotAxis(F, U, ms * w->yaw * kDeg);   R = RotAxis(R, U, ms * w->yaw * kDeg); }
    if (w->pitch) { F = RotAxis(F, R, w->pitch * kDeg); U = RotAxis(U, R, w->pitch * kDeg); }
    if (w->roll)  { R = RotAxis(R, F, ms * w->roll * kDeg);  U = RotAxis(U, F, ms * w->roll * kDeg); }
}
static bool GunWorldHand(WeaponCfg* w, int hand, V3& Fw, V3& Rw, V3& Uw, V3& origin)
{
    V3 F, R, U;
    if (hand != 1 && !g_hand[0].grip.valid) return false;
    if (!GunFrameAxes(w, hand, true, F, R, U)) return false;      // (the hand's axes turned by the gun's own trims)
    float ms = hand == 1 ? 1.0f : -1.0f;
    Fw = ToWorldDir(F); Rw = ToWorldDir(R); Uw = ToWorldDir(U);
    V3 handPos = ToWorldPos(g_hand[hand].grip.pos);
    // The mesh origin sits away from the grip by the grip offset (mesh space: forward, right, up),
    // plus where the model's handle is, so the handle - not the model's origin - is in your palm.
    float ax = w->gx, ay = ms * w->gy, az = w->gz;
    float hA, hU;
    if (GunHandle(w, hA, hU)) { float k = w->scale * g_gameDS; ax += hA * k; az += hU * k; }
    origin = sub(handPos, add(add(mul(Fw, ax), mul(Rw, ay)), mul(Uw, az)));
    return true;
}
static bool GunWorld(WeaponCfg* w, V3& Fw, V3& Rw, V3& Uw, V3& origin) { return GunWorldHand(w, 1, Fw, Rw, Uw, origin); }

static DWORD g_gunHeldMs = 0;
static V3 AxisVec(int a) { V3 v = v3(0, 0, 0); float s = (a & 1) ? -1.0f : 1.0f; if (a / 2 == 0) v.x = s; else if (a / 2 == 1) v.y = s; else v.z = s; return v; }
static V3 cross(V3 a, V3 b) { return v3(a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x); }
static int SnapAxis(V3 v, int exclude, float& conf)
{
    float c[3] = { v.x, v.y, v.z }; int best = -1; conf = 0;
    for (int i = 0; i < 3; ++i) if (i != exclude / 2 || exclude < 0) if (fabsf(c[i]) > conf) { conf = fabsf(c[i]); best = i * 2 + (c[i] < 0 ? 1 : 0); }
    return best;
}

float* Motion_HeldWeaponScale(const char** name)
{
    if (!g_weaponName[0] || strncmp(g_weaponName, "3P.", 3) != 0) return nullptr;
    WeaponCfg* w = GetWeaponCfg(g_weaponName);
    if (name) *name = w->name;
    return &w->base;                                         // (its own size: Gun size goes on top - Motion_WeaponScale)
}
void Motion_ResetHeldWeapon()
{
    if (!g_weaponName[0]) return;
    WeaponCfg* w = GetWeaponCfg(g_weaponName);
    bool tp = strncmp(w->name, "3P.", 3) == 0;
    w->gx = tp ? 0.0f : g_cfg.gripForward; w->gy = tp ? 0.0f : g_cfg.gripRight; w->gz = tp ? 0.0f : g_cfg.gripUp;
    w->pitch = w->yaw = w->roll = 0;
    w->base = tp ? g_cfg.thirdPersonScale : 1.0f;
    w->scale = w->base * GunMul(w);
    w->mf = w->mu = -1; w->autoAxes = tp; w->bboxTried = false; w->userSized = false; w->sizeLogged = false;
    char sec[96]; snprintf(sec, sizeof(sec), "Weapon.%s", w->name);
    WritePrivateProfileStringA(sec, nullptr, nullptr, g_iniPath);     // delete the saved section
    g_calib = false;
    Log("Calibration for '%s' reset to defaults%s", w->name, tp ? " (orientation will be detected again)" : "");
}
void Motion_SaveHeldWeapon() { if (g_weaponName[0]) GetWeaponCfg(g_weaponName)->userSized = true; if (g_weaponName[0]) SaveWeaponCfg(GetWeaponCfg(g_weaponName)); }

// ---- the commando's own hold for every gun he can carry
// Each gun's first-person model (arms and gun, HudArms*) has the gun hanging on the right hand's weaponAttach_R
// bone, and in every one of them the hand sits on that bone the same way - the same hand, the same socket. The
// third-person models are the same guns in that bone's frame: the clone guns exactly (which is why the DC-17m and
// DC-15s already use the commando's grip), the others too once scaled and shifted as below (worked out offline
// by fitting each third-person model onto its first-person gun). So every one of them can be held the way the
// commando holds the DC-17m: the game's rifle grip, at the game's first-person proportions (gun and hand to the
// same scale, your hand its real size) - and they come out as big as they are in the game, relative to the hand.
// Point in the socket frame = scale * point in the third-person model + offset (model units).
// grip: which of the commando's hands (art.h: g_art.grip) holds it - the hand from that gun's own first-person
// arms. On the heavy repeater the game's hand is on the top carrying handle, and on the elite beam it is inside the
// gun, rolled flat; those two guns sit off the DC-17m's place by the offsets below (worked out offline from the
// arms' idle animation: the hand's fist put where your hand is, the gun moved with it - barrel still along your aim).
// lgrip / lx ly lz: a handle for your other hand, as the game's first-person idle holds it - the left-hand mesh
// (g_art.grip) and the middle of the handle in the socket frame (forward, right, up). Bracing those guns puts your
// left hand there.
struct SocketFit { const char* mesh; float s, tx, ty, tz; int grip; int lgrip; float lx, ly, lz; };
static const SocketFit kSocketFits[] = {
    { "TrandoshanUzi",     1.000f, 0.0f,    0.0f,   0.0f,    2, 0 },                            // SMG
    { "TrandoshanShotgun", 0.850f, 0.0f,    0.0f,   0.0f,    3, 8, 31.962f, -12.935f, 4.732f },  // shotgun: its side handle
    { "TrandoshanRifle",   1.000f, -5.091f, 1.125f, -8.049f, 4, 9, 20.131f, -15.769f, -23.147f },// LS-150 heavy repeater: hand
                                                                                                // on its top handle, other
                                                                                                // hand on its side grip
    { "TrandoshanConc",    1.000f, 1.13f,   -0.2f,  -0.71f,  5, 0 },                            // concussion rifle
    { "WookieeRocket",     1.000f, 0.0f,    0.0f,   0.0f,    0, 0 },                            // Wookiee rocket launcher
                                                                                                // (rear grip, rifle hand)
    { "WookieeBow",        0.850f, 0.0f,    0.0f,   0.0f,    6, 0 },                            // bowcaster
    { "EliteBeam",         1.000f, -6.755f, 5.435f, -1.854f, 7, 0 },                            // Geonosian elite beam
};
// Where the DC-17m's handle is in that frame (as GunHandle finds it on the blaster): the hand goes there for all of them.
static const float kSocketHandleA = -8.109f, kSocketHandleU = -3.533f, kSocketHandleLo = -11.426f;
static const SocketFit* SocketFitFor(void* sm)
{
    const char* nm = sm ? UE2_ObjName(sm) : nullptr;
    if (!nm) return nullptr;
    for (const SocketFit& f : kSocketFits) if (_stricmp(nm, f.mesh) == 0) return &f;
    return nullptr;
}
// The actor's place for a model drawn in the socket frame: its own origin is off the socket's by the fit's offset.
static void SocketShift(const WeaponCfg* w, float k, FVector& loc, const FRotator& rot)
{
    if (!w->socket) return;
    float p = rot.Pitch * kRotToRad, y = rot.Yaw * kRotToRad, rl = rot.Roll * kRotToRad;
    float cp = cosf(p), sp = sinf(p), cy = cosf(y), sy = sinf(y), cr = cosf(rl), sr = sinf(rl);
    float X[3] = { cp * cy, cp * sy, sp };
    float Y[3] = { sr * sp * cy - cr * sy, sr * sp * sy + cr * cy, -sr * cp };
    float Z[3] = { -(cr * sp * cy + sr * sy), cy * sr - cr * sp * sy, cr * cp };
    // socket point 0 is model point -t/s: the model's origin sits at socket point t (model drawn at k * s)
    const float* t = w->sockT;
    loc.X += k * (X[0] * t[0] + Y[0] * t[1] + Z[0] * t[2]);
    loc.Y += k * (X[1] * t[0] + Y[1] * t[1] + Z[1] * t[2]);
    loc.Z += k * (X[2] * t[0] + Y[2] * t[1] + Z[2] * t[2]);
}

// The model's own shape tells which way it points: a gun is longest along its barrel, taller than
// it is wide, and extends further forward of the hand (barrel) than behind it, and further above the
// hand (barrel, sights) than below it. The mesh's bounding box is read from the StaticMesh object.
static void BBoxFromMesh(void* sm, WeaponCfg* w);
static void BBoxAxes(void* tp, WeaponCfg* w)
{
    // Actor.StaticMesh: found by scanning the actor for a pointer to an object of class StaticMesh
    void* sm = nullptr;
    for (int off = 0x30; off < 0x600 && !sm; off += 4) {
        if (IsBadReadPtr((uint8_t*)tp + off, 4)) break;
        void* p = *(void**)((uint8_t*)tp + off);
        if (!p || ((uintptr_t)p & 3) || IsBadReadPtr(p, 0x40)) continue;
        void* cls = *(void**)((uint8_t*)p + 0x24);
        if (!cls || IsBadReadPtr(cls, 0x30)) continue;
        char cn[64] = "";
        if (UE2_ClassName(p, cn, sizeof(cn)) && strcmp(cn, "StaticMesh") == 0) sm = p;
    }
    BBoxFromMesh(sm, w);
}
static void BBoxFromMesh(void* sm, WeaponCfg* w)
{
    if (!sm || IsBadReadPtr(sm, 0x80)) { Log("3P weapon '%s': no static mesh to measure - using the body pose to orient it", w->name); return; }
    for (int off = 0x20; off <= 0x60; off += 4) {
        const float* b = (const float*)((uint8_t*)sm + off);
        bool ok = true;
        for (int k = 0; k < 6; ++k) if (!(b[k] == b[k]) || fabsf(b[k]) > 2000.0f) ok = false;
        if (!ok) continue;
        float ext[3] = { b[3] - b[0], b[4] - b[1], b[5] - b[2] };
        if (ext[0] < 0.5f || ext[1] < 0.5f || ext[2] < 0.5f) continue;
        if ((*((const uint8_t*)sm + off + 24) & 1) == 0) continue;           // FBox::IsValid
        if (const SocketFit* f = SocketFitFor(sm)) {     // a gun the commando holds: his own grip, in the socket frame
            w->socket = true; w->sockS = f->s; w->sockT[0] = f->tx; w->sockT[1] = f->ty; w->sockT[2] = f->tz;
            w->sockGrip = f->grip;
            w->sockLGrip = f->lgrip; w->sockL[0] = f->lx; w->sockL[1] = f->ly; w->sockL[2] = f->lz;
            for (int k = 0; k < 3; ++k) {
                w->rawMin[k] = b[k]; w->rawMax[k] = b[3 + k];
                w->bmin[k] = f->s * b[k] + w->sockT[k]; w->bmax[k] = f->s * b[3 + k] + w->sockT[k];
            }
            w->mf = 0; w->mu = 4; w->autoAxes = false;
            w->haveBox = true; w->sm = sm;
            Log("3P weapon '%s': the game's first-person %s is the same gun - held in the commando's own grip, as in the game "
                "(%.0f units long in the grip's frame)", w->name, f->mesh, w->bmax[0] - w->bmin[0]);
            return;
        }
        w->socket = false;
        if (strstr(w->name, "BactaHealer")) {
            // BactaHealer emitter paddles point +X, grip is vertical along +Z (bbox z taller than x, so skip auto-axes).
            w->mf = 0; w->mu = 4; w->autoAxes = false;
            for (int k = 0; k < 3; ++k) { w->bmin[k] = b[k]; w->bmax[k] = b[3 + k]; }
            w->haveBox = true; w->sm = sm;
            Log("3P weapon '%s': revive tool oriented +X forward, +Z up", w->name);
            return;
        }
        // barrel = longest axis, top = the longer of the other two
        int a = 0; for (int k = 1; k < 3; ++k) if (ext[k] > ext[a]) a = k;
        int u = -1; for (int k = 0; k < 3; ++k) if (k != a && (u < 0 || ext[k] > ext[u])) u = k;
        int s = 3 - a - u;
        if (ext[a] < ext[u] * 1.25f) { Log("3P weapon '%s': model too boxy to orient from its shape", w->name); return; }
        bool fwdPos = b[3 + a] > -b[a];        // more of the gun in front of the hand than behind
        bool upPos  = b[3 + u] > -b[u];        // more above the hand than below
        w->mf = a * 2 + (fwdPos ? 0 : 1);
        w->mu = u * 2 + (upPos ? 0 : 1);
        w->autoAxes = false;
        for (int k = 0; k < 3; ++k) { w->bmin[k] = b[k]; w->bmax[k] = b[3 + k]; }
        w->haveBox = true; w->sm = sm;
        static const char* nm[6] = { "+X", "-X", "+Y", "-Y", "+Z", "-Z" };
        float lenM = ext[a] * w->scale / g_cfg.worldScale;
        Log("3P weapon '%s': model %.0f x %.0f x %.0f units -> barrel mesh %s, top mesh %s; %.2f m long at size %.2f",
            w->name, ext[a], ext[u], ext[s], nm[w->mf], nm[w->mu], lenM, w->scale);
        return;
    }
    Log("3P weapon '%s': could not read the model's size - using the body pose to orient it", w->name);
}

// The model's vertex list (StaticMesh vertex stream), found by its shape: an array of points that all
// lie inside the bounding box, each followed by a unit-length normal.
static bool FindVerts(WeaponCfg* w)
{
    if (w->vertsTried) return w->verts != nullptr;
    if (!w->sm) return false;                           // not measured yet (in this level): try again later
    w->vertsTried = true;
    const uint8_t* sm = (const uint8_t*)w->sm;
    if (IsBadReadPtr(sm, 0x410)) return false;
    const float* lo = w->socket ? w->rawMin : w->bmin;   // the model's own box (socket guns: before the fit)
    const float* hi = w->socket ? w->rawMax : w->bmax;
    auto inBox = [&](const float* v) {
        for (int k = 0; k < 3; ++k) if (!(v[k] >= lo[k] - 1.0f && v[k] <= hi[k] + 1.0f)) return false;
        return true;
    };
    for (int off = 0x40; off < 0x400; off += 4) {
        const uint8_t* data = *(const uint8_t* const*)(sm + off);
        int num = *(const int*)(sm + off + 4), mx = *(const int*)(sm + off + 8);
        if (!data || num < 12 || num > 200000 || mx < num) continue;
        static const int strides[] = { 24, 32, 36, 40, 44, 48 };
        for (int st : strides) {
            if (IsBadReadPtr(data, (size_t)num * st)) continue;
            bool ok = true;
            int step = num / 16 + 1;
            for (int i = 0; i < num && ok; i += step) {
                const float* v = (const float*)(data + (size_t)i * st);
                float nl = v[3] * v[3] + v[4] * v[4] + v[5] * v[5];
                if (!inBox(v) || nl < 0.8f || nl > 1.2f) ok = false;
            }
            if (ok) {   // always our own copy of the positions (socket guns: in the socket frame) - never a pointer
                        // into the engine's mesh, which a level change or garbage collection frees under us
                const float z0[3] = { 0, 0, 0 };
                const float sc = w->socket ? w->sockS : 1.0f; const float* tt = w->socket ? w->sockT : z0;
                float* cp = (float*)malloc((size_t)num * 12);
                if (!cp) return false;
                for (int i = 0; i < num; ++i) {
                    const float* v = (const float*)(data + (size_t)i * st);
                    for (int k = 0; k < 3; ++k) cp[i * 3 + k] = sc * v[k] + tt[k];
                }
                free(w->sockVerts);
                w->sockVerts = cp;
                data = (const uint8_t*)cp; st = 12;
            }
            if (ok) {
                w->verts = data; w->nVerts = num; w->vStride = st;
                Log("3P weapon '%s': %d mesh vertices found - the support hand will sit on the gun's underside", w->name, num);
                return true;
            }
        }
    }
    Log("3P weapon '%s': mesh vertices not found - support hand goes under the whole gun", w->name);
    return false;
}

// The underside from the game's own model (art.cpp MakeUnders: from its triangles), where it's been read: the lowest
// point of its surface under its centre line at that place along the barrel, in the frame the vertices below are in
// (socket guns: the commando's grip frame). The nearest vertices alone could be the top of the gun or inside it, where
// a long face has its corners far either side - that put your other hand in the gun. False: not read (yet), or not a
// gun RCVR reads, or not one held barrel +X, top +Z.
static bool GunUndersideArt(WeaponCfg* w, float alongU, float& bottom, float& centre)
{
    if (!(Art_Ready() & ART_UNDER) || !w->sm || w->mf != 0 || w->mu != 4) return false;
    if (w->underSm != w->sm) {
        w->underSm = w->sm; w->underIdx = -1;
        const char* nm = UE2_IsLive(w->sm) ? UE2_ObjName(w->sm) : nullptr;
        for (int i = 0; nm && i < g_art.nUnder && i < kNumUnder; ++i) if (_stricmp(nm, g_art.under[i].mesh) == 0) { w->underIdx = i; break; }
        static int logs = 0;
        if (logs++ < 16) Log("Two-handed: '%s' - your other hand holds it under %s", w->name,
                             w->underIdx >= 0 ? "its model's own underside (read from the game's files)" : "its nearest vertices (a model RCVR doesn't read)");
    }
    if (w->underIdx < 0) return false;
    const GunUnder& u = g_art.under[w->underIdx];
    const float s = w->socket ? w->sockS : 1.0f;
    if (!(s > 0.0f) || u.n < 2 || !(u.step > 0.0f)) return false;
    const float tx = w->socket ? w->sockT[0] : 0.0f, ty = w->socket ? w->sockT[1] : 0.0f, tz = w->socket ? w->sockT[2] : 0.0f;
    float f = ((alongU - tx) / s - u.x0) / u.step;
    if (f < 0.0f) f = 0.0f;
    if (f > (float)(u.n - 1)) f = (float)(u.n - 1);
    int i = (int)f; if (i > u.n - 2) i = u.n - 2;
    const float z = u.z[i] < u.z[i + 1] ? u.z[i] : u.z[i + 1];   // (the lower of the two either side: never up into a step)
    bottom = s * z + tz; centre = s * u.yc + ty;
    return true;
}
// Bottom of the gun (along its 'up' mesh axis) and its side-to-side centre, around a point `alongU`
// mesh units in front of the grip. Both returned in mesh units, in the gun's up / right directions.
static bool GunUnderside(WeaponCfg* w, float alongU, float& bottom, float& centre)
{
    if (GunUndersideArt(w, alongU, bottom, centre)) return true;
    if (!FindVerts(w)) return false;
    int a = w->mf / 2, u = w->mu / 2, c = 3 - a - u;
    float sa = (w->mf & 1) ? -1.0f : 1.0f, su = (w->mu & 1) ? -1.0f : 1.0f;
    // the third mesh axis maps to gun 'left' (F x U); right = -that
    int cw = (a + 1) % 3 == u ? 1 : -1;     // handedness of (a,u,c) as a permutation
    float sc = -(float)cw * sa * su;         // sign turning mesh c into gun 'right'
    float lo = 1e9f, cmin = 1e9f, cmax = -1e9f;
    for (float win = 2.0f; win <= 8.0f && lo > 1e8f; win *= 2.0f) {
        for (int i = 0; i < w->nVerts; ++i) {
            const float* v = (const float*)(w->verts + (size_t)i * w->vStride);
            if (fabsf(v[a] * sa - alongU) > win) continue;
            float h = v[u] * su;
            if (h < lo) lo = h;
            float r = v[c] * sc;
            if (r < cmin) cmin = r; if (r > cmax) cmax = r;
        }
    }
    if (lo > 1e8f) return false;
    bottom = lo; centre = 0.5f * (cmin + cmax);
    return true;
}

// Where the handle is (mesh units, along the barrel / up), found from the model: the part of the gun
// that hangs below its middle near the model's origin. The palm goes a little below the top of it.
static bool GunHandle(WeaponCfg* w, float& aOut, float& uOut)
{
    if (strncmp(w->name, "3P.", 3) != 0 || !w->haveBox || w->mf < 0 || w->mu < 0) return false;
    if (w->handleTried) { aOut = w->handleA; uOut = w->handleU; return w->haveHandle; }
    if (w->socket) {                                     // the commando's hand sits where it does on the DC-17m
        w->handleTried = true; w->haveHandle = true;
        w->handleA = kSocketHandleA; w->handleU = kSocketHandleU; w->handleLo = kSocketHandleLo;
        aOut = w->handleA; uOut = w->handleU;
        return true;
    }
    w->handleTried = true; w->haveHandle = false;
    if (!FindVerts(w)) return false;
    int a = w->mf / 2, u = w->mu / 2;
    float sa = (w->mf & 1) ? -1.0f : 1.0f, su = (w->mu & 1) ? -1.0f : 1.0f;
    float L = w->bmax[a] - w->bmin[a];
    float hTop = (su > 0 ? w->bmax[u] : -w->bmin[u]), hBot = (su > 0 ? w->bmin[u] : -w->bmax[u]);
    float hMid = 0.5f * (hTop + hBot);
    // lowest point near the origin (the handle bottom)
    float lo = 1e9f, aLo = 0;
    for (int i = 0; i < w->nVerts; ++i) {
        const float* v = (const float*)(w->verts + (size_t)i * w->vStride);
        float al = v[a] * sa, h = v[u] * su;
        if (al > -0.35f * L && al < 0.20f * L && h < hMid && h < lo) { lo = h; aLo = al; }
    }
    if (lo > 1e8f) return false;
    // handle centre-line: average position of the vertices in its lower half, near that bottom point
    // (not the whole window - on the DC-17m that took in the block under the front of the gun and put
    // the hand 6 units forward of the handle)
    float sumA = 0; int n = 0;
    for (int i = 0; i < w->nVerts; ++i) {
        const float* v = (const float*)(w->verts + (size_t)i * w->vStride);
        float al = v[a] * sa, h = v[u] * su;
        if (al > -0.35f * L && al < 0.20f * L && fabsf(al - aLo) < 0.15f * L && h < lo + 0.5f * (hMid - lo)) { sumA += al; ++n; }
    }
    if (n < 4) return false;
    w->handleA = sumA / n;
    w->handleU = lo + 0.62f * (hMid - lo);          // palm sits in the upper part of the handle
    w->handleLo = lo;                               // bottom of the handle
    w->haveHandle = true;
    Log("3P weapon '%s': handle found %.1f units %s and %.1f units %s the model origin - it goes in your palm",
        w->name, fabsf(w->handleA), w->handleA >= 0 ? "ahead of" : "behind", fabsf(w->handleU), w->handleU >= 0 ? "above" : "below");
    aOut = w->handleA; uOut = w->handleU;
    return true;
}

// Mesh extent along a signed mesh axis (0=+X 1=-X ...): how far the model reaches that way from its origin.
static float Reach(const WeaponCfg* w, int ax)
{
    int k = ax / 2;
    return (ax & 1) ? -w->bmin[k] : w->bmax[k];
}
// (g_gameDS is defined above GunWorld)
      // the held model's own DrawScale (the game's), seen while drawing

// The clone weapons' third-person models are built in the same frame as the game's first-person gun
// (same origin and axes, to a fraction of a unit), so the commando's own grip from the first-person
// arms fits them exactly: 0 = DC-17m (blaster, sniper and anti-armour share the handle), 1 = DC-15s.
static int ExactGrip(const WeaponCfg* w)
{
    if (strncmp(w->name, "3P.", 3) != 0 || w->mf != 0 || w->mu != 4) return -1;   // barrel +X, top +Z
    if (w->socket) return w->sockGrip;                                             // that gun's own hand, in the socket frame
    if (strstr(w->name, "DC17m") && !strstr(w->name, "Ammo")) return 0;
    if (strcmp(w->name, "3P.DC15Attachment") == 0) return 1;
    return -1;
}

static WeaponCfg* HeldCfg() { return (g_weaponName[0] && strncmp(g_weaponName, "3P.", 3) == 0) ? GetWeaponCfg(g_weaponName) : nullptr; }
// The gun drawn in your hand - its third-person model, or the game's first-person gun: whose calibration places it.
static WeaponCfg* DrawnCfg() { return g_weaponName[0] ? GetWeaponCfg(g_weaponName) : nullptr; }

// The middle of a gun's muzzle, from its model: its front - the furthest point along the barrel with a few vertices
// within a couple of units behind it (the heavy repeater has a lone spike 38 units past its barrel) - and the middle of
// those vertices across and up (their medians: a part beside the barrel's end doesn't pull it sideways). Mesh units in
// the frame its vertices are in: forward along the barrel, right, up. Measured once per model. The shots used to leave
// from a line through your palm (MuzzleFwd): on the DC-17m 14 units under its barrel, and short of its end.
static int CmpF(const void* a, const void* b) { float x = *(const float*)a, y = *(const float*)b; return x < y ? -1 : x > y ? 1 : 0; }
static bool GunMuzzle(WeaponCfg* w, float& fwd, float& right, float& up)
{
    if (w->muzzleTried) { fwd = w->muzF; right = w->muzR; up = w->muzU; return w->haveMuzzle; }
    if (strncmp(w->name, "3P.", 3) != 0 || !w->haveBox || w->mf < 0 || w->mu < 0) return false;
    if (!FindVerts(w)) return false;                       // (not read yet in this level: again later)
    w->muzzleTried = true; w->haveMuzzle = false;
    const int a = w->mf / 2, u = w->mu / 2, c = 3 - a - u;
    const float sa = (w->mf & 1) ? -1.0f : 1.0f, su = (w->mu & 1) ? -1.0f : 1.0f;
    const int cw = (a + 1) % 3 == u ? 1 : -1;              // (the third mesh axis into the gun's right, as GunUnderside)
    const float sc = -(float)cw * sa * su;
    const float L = w->bmax[a] - w->bmin[a];
    const float win = fmaxf(1.0f, 0.03f * L);
    auto at = [&](int i) { return (const float*)(w->verts + (size_t)i * w->vStride); };
    float front = 1e30f;                                   // (below this: the next one down)
    bool found = false;
    for (int tries = 0; tries < 64 && !found; ++tries) {
        float f = -1e30f;
        for (int i = 0; i < w->nVerts; ++i) { const float al = at(i)[a] * sa; if (al < front && al > f) f = al; }
        if (!(f > -1e29f)) break;
        int n = 0;
        for (int i = 0; i < w->nVerts && n < 3; ++i) { const float al = at(i)[a] * sa; if (al <= f && al >= f - win) ++n; }
        front = f;
        found = n >= 3;
    }
    static float hs[512], rs[512];
    int n = 0;
    if (found)
        for (int i = 0; i < w->nVerts && n < 512; ++i) {
            const float* v = at(i);
            const float al = v[a] * sa;
            if (al > front || al < front - win) continue;
            hs[n] = v[u] * su; rs[n] = v[c] * sc; ++n;
        }
    if (n < 3) { Log("3P weapon '%s': its muzzle couldn't be found on its model - the shots leave %.0f units in front of your hand",
                     w->name, MuzzleFwd()); return false; }
    qsort(hs, (size_t)n, sizeof(float), CmpF); qsort(rs, (size_t)n, sizeof(float), CmpF);
    w->muzF = front; w->muzR = rs[n / 2]; w->muzU = hs[n / 2];
    w->haveMuzzle = true;
    float hA = 0.0f, hU = 0.0f;
    const bool hd = GunHandle(w, hA, hU);
    Log("3P weapon '%s': muzzle %.1f units in front of %s and %.1f %s it, %.1f to the side (%d vertices at its front) - "
        "the shots leave from there", w->name, w->muzF - (hd ? hA : 0.0f), hd ? "its handle" : "the model's origin",
        fabsf(w->muzU - (hd ? hU : 0.0f)), w->muzU >= (hd ? hU : 0.0f) ? "above" : "below", w->muzR, n);
    fwd = w->muzF; right = w->muzR; up = w->muzU;
    return true;
}
// The muzzle of the gun in a hand as it's drawn (world: 1 the gun hand, 0 the second pistol), a unit in front of it -
// where its shots leave, and the line the crosshair and the scope go by. False: no model to find it on (the
// first-person gun, a model not read yet) - then MuzzleFwd() in front of the hand.
static bool DrawnMuzzle(int hand, V3& out)
{
    WeaponCfg* w = HeldCfg();
    if (!w || !g_cfg.thirdPersonWeapon) return false;
    float f, r, u;
    if (!GunMuzzle(w, f, r, u)) return false;
    V3 gF, gR, gU, gO;
    if (!GunWorldHand(w, hand, gF, gR, gU, gO)) return false;
    const float k = w->scale * g_gameDS;                   // world units per mesh unit, as it's drawn
    if (!(k > 0.0f) || k > 50.0f) return false;
    out = add(gO, add(add(mul(gF, (f + 1.0f) * k), mul(gR, r * k)), mul(gU, u * k)));
    return true;
}
// How the game draws a gun's bolt (the first shot of each gun's): its speed, whether it's one of the engine's laser
// bolts, its own look, and the effect it carries (Projectile.ProjectileEffect, spawned as its ParticleFX) - where that
// sits and how far its streak reaches. In VR the streak's tail shows behind the gun for a frame or two as it's fired:
// what's logged here is what it takes to start it at the muzzle instead.
static struct { void* proj; double t0; V3 at, dir; char cls[64]; } g_shotFx = {};
static int OffIn(const char* c, const char* n) { int o = UE2_PropOffsetIn(c, n); return (o >= 0x28 && o < 0x2000) ? o : -1; }
static void ShotLook(void* proj, const char* cls, V3 at, V3 dir)
{
    static bool init = false; static int oSpeed, oEffect, oDrawType, oMesh, oMeshV, oScale, oScale3D, oBolt = -1; static uint32_t mBolt = 0;
    if (!init) {
        init = true;
        oMeshV = OffIn("Actor", "Mesh");
        oSpeed = OffIn("Projectile", "Speed"); oEffect = OffIn("Projectile", "ProjectileEffect");
        oDrawType = OffIn("Actor", "DrawType"); oMesh = OffIn("Actor", "StaticMesh"); oScale = OffIn("Actor", "DrawScale"); oScale3D = OffIn("Actor", "DrawScale3D");
        int o; uint32_t m; if (UE2_BoolProp("Projectile", "bLaserBolt", o, m)) { oBolt = o; mBolt = m; }
    }
    auto rd = [&](int o, int n) { return o >= 0 && !IsBadReadPtr((uint8_t*)proj + o, n); };
    float speed = rd(oSpeed, 4) ? *(float*)((uint8_t*)proj + oSpeed) : -1.0f;
    bool bolt = rd(oBolt, 4) && (*(uint32_t*)((uint8_t*)proj + oBolt) & mBolt) != 0;
    void* fxCls = rd(oEffect, 4) ? *(void**)((uint8_t*)proj + oEffect) : nullptr;
    int drawType = rd(oDrawType, 1) ? *((uint8_t*)proj + oDrawType) : -1;
    void* mesh = rd(oMesh, 4) ? *(void**)((uint8_t*)proj + oMesh) : nullptr;
    if (!mesh && rd(oMeshV, 4)) mesh = *(void**)((uint8_t*)proj + oMeshV);    // (drawn as a mesh: its Mesh, not a StaticMesh)
    float scale = rd(oScale, 4) ? *(float*)((uint8_t*)proj + oScale) : 0.0f;
    FVector s3 = rd(oScale3D, 12) ? *(FVector*)((uint8_t*)proj + oScale3D) : FVector{ 0, 0, 0 };
    const char* fxName = fxCls && UE2_IsLive(fxCls) ? UE2_ObjName(fxCls) : nullptr;
    const char* meshName = mesh && UE2_IsLive(mesh) ? UE2_ObjName(mesh) : nullptr;
    Log("Shots: '%s' - speed %.0f units/s (%.0f a frame at 90 Hz)%s, drawn as type %d%s%s, size %.2f (%.2f x %.2f x %.2f), its effect %s",
        cls, speed, speed / 90.0f, bolt ? ", one of the engine's laser bolts" : "", drawType, meshName ? " with " : "", meshName ? meshName : "",
        scale, s3.X, s3.Y, s3.Z, fxName ? fxName : "none");
    g_shotFx.proj = proj; g_shotFx.t0 = NowSec(); g_shotFx.at = at; g_shotFx.dir = dir;
    snprintf(g_shotFx.cls, sizeof(g_shotFx.cls), "%s", cls);
}
// ...a tick or more later: its effect, once the game has spawned it (each tick until then, for up to a second)
static void ShotLookFollow()
{
    if (!g_shotFx.proj) return;
    void* proj = g_shotFx.proj;
    char pc[96] = "";                                              // (still that bolt - not another object in its place)
    if (NowSec() - g_shotFx.t0 > 1.0 || !UE2_IsLive(proj) || !UE2_ClassName(proj, pc, sizeof(pc)) || strcmp(pc, g_shotFx.cls) != 0) {
        Log("Shots: '%s' - gone before its effect could be looked at", g_shotFx.cls); g_shotFx.proj = nullptr; return;
    }
    static bool init = false; static int oFX, oEmitters, oSize, oDir, oOffset, oMax, oMeshE, oBeam, oCoord;
    if (!init) {
        init = true;
        oCoord = OffIn("ParticleEmitter", "CoordinateSystem");     // (1: its particles move with it - so drawn moved, it shows moved)
        oFX = OffIn("Projectile", "ParticleFX"); oEmitters = OffIn("Emitter", "Emitters");
        oSize = OffIn("ParticleEmitter", "StartSizeRange"); oDir = OffIn("ParticleEmitter", "UseDirectionAs");
        oOffset = OffIn("ParticleEmitter", "StartLocationOffset"); oMax = OffIn("ParticleEmitter", "MaxParticles");
        oMeshE = OffIn("MeshEmitter", "StaticMesh"); oBeam = OffIn("BeamEmitter", "BeamDistanceRange");
    }
    if (oFX < 0 || IsBadReadPtr((uint8_t*)proj + oFX, 4)) { Log("Shots: '%s' - Projectile.ParticleFX not found", g_shotFx.cls); g_shotFx.proj = nullptr; return; }
    void* fx = *(void**)((uint8_t*)proj + oFX);
    if (!fx) return;                                               // (not spawned yet)
    g_shotFx.proj = nullptr;
    if (!UE2_IsLive(fx)) return;
    int offLoc, offRot;
    char fc[96] = "?"; UE2_ClassName(fx, fc, sizeof(fc));
    V3 pl = g_shotFx.at, el = g_shotFx.at;
    if (UE2_ActorOffsets(offLoc, offRot) && !IsBadReadPtr((uint8_t*)proj + offLoc, 12) && !IsBadReadPtr((uint8_t*)fx + offLoc, 12)) {
        const FVector& a = *(const FVector*)((uint8_t*)proj + offLoc); const FVector& b = *(const FVector*)((uint8_t*)fx + offLoc);
        pl = v3(a.X, a.Y, a.Z); el = v3(b.X, b.Y, b.Z);
    }
    Log("Shots: '%s' - after %.0f ms it's %.0f units on; its effect %s sits %+.1f units along its flight from it",
        g_shotFx.cls, (NowSec() - g_shotFx.t0) * 1000.0, len(sub(pl, g_shotFx.at)), fc, dot(sub(el, pl), g_shotFx.dir));
    if (oEmitters < 0 || IsBadReadPtr((uint8_t*)fx + oEmitters, 8)) return;
    void** data = *(void***)((uint8_t*)fx + oEmitters);
    int n = *(int*)((uint8_t*)fx + oEmitters + 4);
    if (!data || n <= 0 || n > 32 || IsBadReadPtr(data, n * 4)) return;
    for (int i = 0; i < n && i < 6; ++i) {
        uint8_t* e = (uint8_t*)data[i];
        if (!e || !UE2_IsLive(e)) continue;
        char ec[96] = "?"; UE2_ClassName(e, ec, sizeof(ec));
        auto ok = [&](int o, int sz) { return o >= 0 && !IsBadReadPtr(e + o, sz); };
        const float* sr = ok(oSize, 24) ? (const float*)(e + oSize) : nullptr;
        const float* lo = ok(oOffset, 12) ? (const float*)(e + oOffset) : nullptr;
        void* em = (strstr(ec, "Mesh") && ok(oMeshE, 4)) ? *(void**)(e + oMeshE) : nullptr;
        const float* br = (strstr(ec, "Beam") && ok(oBeam, 8)) ? (const float*)(e + oBeam) : nullptr;
        char extra[160] = "";
        if (em && UE2_IsLive(em)) snprintf(extra, sizeof(extra), ", mesh %s", UE2_ObjName(em));
        else if (br) snprintf(extra, sizeof(extra), ", beam %.0f..%.0f long", br[0], br[1]);
        Log("Shots:   its emitter %d: %s - size x %.1f..%.1f y %.1f..%.1f z %.1f..%.1f, direction as %d, start offset (%.1f, %.1f, %.1f), up to %d at once, "
            "coordinates %d%s",
            i, ec, sr ? sr[0] : 0.0f, sr ? sr[1] : 0.0f, sr ? sr[2] : 0.0f, sr ? sr[3] : 0.0f, sr ? sr[4] : 0.0f, sr ? sr[5] : 0.0f,
            ok(oDir, 1) ? (int)e[oDir] : -1, lo ? lo[0] : 0.0f, lo ? lo[1] : 0.0f, lo ? lo[2] : 0.0f, ok(oMax, 4) ? *(int*)(e + oMax) : -1,
            ok(oCoord, 1) ? (int)e[oCoord] : -1, extra);
    }
}
// ---- your bolts out of the barrel. The game draws a laser bolt (Projectile.bLaserBolt) with an effect it carries
// (Projectile.ParticleFX): a long sprite along its flight, centred on the shot - the DC-15s's is 10 x 100 x 10 units, so it
// reaches 100 units ahead of the shot and 100 behind. The frame you fired, that rear half reached back past your gun: the
// shot looked as if it came from behind your hand. (In the flat game the shot starts at your eye, so it's behind the
// camera.) Each of your laser bolts - the shot and its effect - is kept hidden until it's as far out of the muzzle as its
// effect reaches (BoltHide, 100%), so the streak starts at the barrel; at most a quarter of a second. Only what's drawn:
// the shot flies and hits as it did. Hidden before each frame is drawn (ue2.cpp hkDraw). v151 hid them for 45 ms instead,
// but a bolt's first 45 ms took it only 70 - 100 units out; and it took the DC-17m's effect (DC_17_Bolt_Proj) for a shot of
// its own, which left it hidden for good.
struct HiddenBolt { void* proj; void* fx; double t0; V3 at; bool projHid, fxHid; int frames; float reach; char cls[48];
                    // Bolts at full speed (BoltFullSpeed, v156): sent off at it yet; where it was a frame ago (the log)
                    bool sent; V3 last;
                    int pathN; float path[14]; bool pathLog, shown;
                    // Bolts drawn from your gun (BoltFromGun, v156): your pawn, and where it was as the bolt was fired
                    void* pawn; V3 pawn0; bool followLogged;
                    // the way it faced as it was made (v157) - and whether "Shots straight down the barrel" turned it that way
                    V3 face; bool turned;
                    int sendLooks; };            // (looked at for its send-off, while it has neither speed nor push yet)
static HiddenBolt g_bolts[24];
static int g_nBolts = 0;
static unsigned g_boltsGen = 0;
static int g_offHidden = -2, g_offPFX = -1, g_offLaserBolt = -1, g_offEmitters = -1, g_offStartSize = -1;
static uint32_t g_maskHidden = 0, g_maskLaserBolt = 0;
static int g_boltLogs = 0;
static const float  kBoltReachDefault = 100.0f;    // (a bolt whose effect can't be measured: the DC-15s's)
static const double kBoltMaxHideS = 0.25;
static bool BoltOffsets()
{
    if (g_offHidden == -2) {
        int o; uint32_t m;
        if (UE2_BoolProp("Actor", "bHidden", o, m)) { g_offHidden = o; g_maskHidden = m; } else g_offHidden = -1;
        if (UE2_BoolProp("Projectile", "bLaserBolt", o, m)) { g_offLaserBolt = o; g_maskLaserBolt = m; }
        g_offPFX = OffIn("Projectile", "ParticleFX");
        g_offEmitters = OffIn("Emitter", "Emitters");
        g_offStartSize = OffIn("ParticleEmitter", "StartSizeRange");
        Log("Bolts: your laser bolts kept hidden until they're as far out of the muzzle as their effect reaches (BoltHide %.0f%%) - "
            "Actor.bHidden %s, Projectile.bLaserBolt %s, ParticleFX %s, its emitters' sizes %s", g_cfg.boltHide,
            g_offHidden >= 0 ? "found" : "NOT found (they can't be hidden)", g_offLaserBolt >= 0 ? "found" : "not found (every shot is hidden)",
            g_offPFX >= 0 ? "found" : "not found (only the shot itself is hidden)",
            g_offEmitters >= 0 && g_offStartSize >= 0 ? "found" : "not found (each taken to reach 100 units)");
    }
    return g_offHidden >= 0;
}
static bool HiddenBit(void* a, bool hide)          // sets it; returns what it was
{
    uint32_t* p = (uint32_t*)((uint8_t*)a + g_offHidden);
    if (IsBadReadPtr(p, 4)) return false;
    const bool was = (*p & g_maskHidden) != 0;
    if (hide) *p |= g_maskHidden; else *p &= ~g_maskHidden;
    return was;
}
// What RCVR has hidden, each once however many of your shots want it hidden: its own state is kept from the first and
// put back when the last lets go. (v151 kept it per shot: two that hid the same effect could leave it hidden for good.)
struct HidRec { void* obj; int refs; bool was; };
static HidRec g_hid[64];
static int g_nHid = 0;
static void HideRef(void* a)
{
    for (int i = 0; i < g_nHid; ++i) if (g_hid[i].obj == a) { ++g_hid[i].refs; return; }
    if (g_nHid >= (int)(sizeof(g_hid) / sizeof(g_hid[0]))) return;      // (full: left as it is)
    g_hid[g_nHid].obj = a; g_hid[g_nHid].refs = 1; g_hid[g_nHid].was = HiddenBit(a, true); ++g_nHid;
}
static void HideUnref(void* a, bool live)          // live: still that object, so it can be put back
{
    for (int i = 0; i < g_nHid; ++i) if (g_hid[i].obj == a) {
        if (--g_hid[i].refs > 0) return;
        if (live) HiddenBit(a, g_hid[i].was);
        g_hid[i] = g_hid[--g_nHid];
        return;
    }
}
// How far a bolt's effect reaches from the shot along its flight: the largest particle its emitters start with
// (Emitter.Emitters' StartSizeRange - a sprite's size reaches that far each way from its middle). 0: can't tell.
static float BoltReach(void* fx)
{
    if (!fx || g_offEmitters < 0 || g_offStartSize < 0 || IsBadReadPtr((uint8_t*)fx + g_offEmitters, 8)) return 0.0f;
    void** data = *(void***)((uint8_t*)fx + g_offEmitters);
    const int n = *(int*)((uint8_t*)fx + g_offEmitters + 4) & 0x1FFFFFFF;   // (the engine's arrays: 29 bits of count, 3 of flags)
    if (!data || n <= 0 || n > 32 || IsBadReadPtr(data, n * 4)) return 0.0f;
    float r = 0.0f;
    for (int i = 0; i < n; ++i) {
        uint8_t* e = (uint8_t*)data[i];
        if (!e || !UE2_IsLive(e) || IsBadReadPtr(e + g_offStartSize, 24)) continue;
        const float* sz = (const float*)(e + g_offStartSize);           // X min/max, Y min/max, Z min/max
        for (int k = 0; k < 6; ++k) if (sz[k] == sz[k] && fabsf(sz[k]) < 5000.0f && fabsf(sz[k]) > r) r = fabsf(sz[k]);
    }
    return r;
}
static int g_pathLogs = 0;                            // (the first bolts' own paths, frame by frame, for the log)
static bool ObjIs(void* obj, const char* sub);        // (further down)
static V3 DirOfRot(const FRotator& r);                // (with "Shots straight down the barrel", further down)
static float AngDeg(V3 a, V3 b);
static void* g_turnedProj = nullptr;                  // the shot "Shots straight down the barrel" last turned onto the barrel
// What the gun in your hand rides on, for "Bolts drawn from your gun": your pawn's place, with its eye height (crouching,
// the game drops the pawn by as much as it raises the eye: the view, and your hands with it, don't jump) and the view's
// lift (crouching for real, your hands stay up as the game's eye goes down).
static bool BoltRef(void* pawn, int offLoc, V3& out)
{
    if (!pawn || !UE2_IsLive(pawn) || offLoc < 0 || IsBadReadPtr((uint8_t*)pawn + offLoc, 12)) return false;
    const FVector& P = *(const FVector*)((uint8_t*)pawn + offLoc);
    if (!(P.X == P.X && P.Y == P.Y && P.Z == P.Z) || fabsf(P.X) > 1e7f || fabsf(P.Y) > 1e7f || fabsf(P.Z) > 1e7f) return false;
    static int offEye = -2;
    if (offEye == -2) offEye = OffIn("Pawn", "EyeHeight");
    float eye = 0.0f;
    if (offEye > 0 && ObjIs(pawn, "Commando") && !IsBadReadPtr((uint8_t*)pawn + offEye, 4)) {
        eye = *(const float*)((uint8_t*)pawn + offEye);
        if (!(eye == eye) || fabsf(eye) > 400.0f) eye = 0.0f;
    }
    out = v3(P.X, P.Y, P.Z + eye + g_liftNow);
    return true;
}
static void BoltTrack(void* proj, const char* cls)
{
    if (!(g_cfg.boltHide > 0.0f || g_cfg.boltFullSpeed || g_cfg.boltFromGun || g_cfg.shotsDownBarrel) || !Motion_Active() || !BoltOffsets()) return;
    if (g_offLaserBolt >= 0) {                     // only the engine's laser bolts - not a rocket, nor a sonic blast
        if (IsBadReadPtr((uint8_t*)proj + g_offLaserBolt, 4) || !(*(uint32_t*)((uint8_t*)proj + g_offLaserBolt) & g_maskLaserBolt)) return;
    }
    if (g_boltsGen != UE2_ObjectsGen()) { g_boltsGen = UE2_ObjectsGen(); g_nBolts = 0; g_nHid = 0; }
    if (g_nBolts >= (int)(sizeof(g_bolts) / sizeof(g_bolts[0]))) return;
    for (int i = 0; i < g_nBolts; ++i) if (g_bolts[i].proj == proj) return;
    int offLoc, offRot;
    HiddenBolt& b = g_bolts[g_nBolts++];
    memset(&b, 0, sizeof(b));
    b.proj = proj; b.t0 = NowSec();
    snprintf(b.cls, sizeof(b.cls), "%s", cls);
    if (UE2_ActorOffsets(offLoc, offRot) && !IsBadReadPtr((uint8_t*)proj + offLoc, 12)) {
        const FVector& L = *(const FVector*)((uint8_t*)proj + offLoc); b.at = v3(L.X, L.Y, L.Z);
    }
    b.last = b.at;
    if (offRot >= 0 && !IsBadReadPtr((uint8_t*)proj + offRot, 12)) b.face = DirOfRot(*(const FRotator*)((uint8_t*)proj + offRot));
    b.turned = g_turnedProj == proj;
    b.pathLog = g_pathLogs < 3;
    if (b.pathLog) ++g_pathLogs;
    void* pawn = g_viewActor;                        // (where you were as it was fired: what you've moved since, it's drawn
    if (BoltRef(pawn, offLoc, b.pawn0)) b.pawn = pawn;   //  moved with you)
}
// Bolts at full speed (BoltFullSpeed, v156). The game's laser bolts don't leave the muzzle at their speed: each starts
// from rest and is sped up to it (a script sets its Acceleration - Projectile.AccelFactor - and the engine's projectile
// physics adds that to its Velocity each tick, held at MaxSpeed: AActor::physProjectile, BoundProjectileVelocity). v155's
// log followed three of them frame by frame: 7, 13, 20, 26 ... units a frame, their 6000 units/s only a tenth of a second
// and some 300 units on. That slow start is what you saw as you strafed: at a run you outpaced them sideways - for a
// tenth of a second they fell back at 15 to 20 degrees off your barrel - so they seemed to come from beside you, not from
// your gun. (v155 took them for waiting at the muzzle, and carried them with you while they waited - they never did.)
// Each one is given its full speed (Projectile.Speed) the first time it's looked at - a frame after it was made, or
// before its first tick for the left pistol's, made in this frame - along its own way: the way it's going, or, not moving
// yet, the way it's being sped up. The engine holds it at MaxSpeed from there as it would have. They still don't carry
// your speed, so they land where your barrel pointed - and only drift a few degrees as you run.
static int g_bsOffSpeed = -2, g_bsOffMax = -2, g_bsOffVel = -2, g_bsOffAccel = -2, g_bsOffFactor = -2;
static int g_sendLogs = 0, g_wayLogs = 0;
static void BoltSend(HiddenBolt& b)
{
    if (b.sent) return;
    b.sent = true;
    if (g_bsOffSpeed == -2) { g_bsOffSpeed = OffIn("Projectile", "Speed"); g_bsOffMax = OffIn("Projectile", "MaxSpeed");
                             g_bsOffVel = OffIn("Actor", "Velocity"); g_bsOffAccel = OffIn("Actor", "Acceleration");
                             g_bsOffFactor = OffIn("Projectile", "AccelFactor"); }
    uint8_t* p = (uint8_t*)b.proj;
    if (g_bsOffSpeed <= 0 || g_bsOffVel <= 0 || IsBadReadPtr(p + g_bsOffSpeed, 4) || IsBadReadPtr(p + g_bsOffVel, 12)) return;
    const float full = *(const float*)(p + g_bsOffSpeed);
    FVector* v = (FVector*)(p + g_bsOffVel);
    float sp = sqrtf(v->X * v->X + v->Y * v->Y + v->Z * v->Z);
    FVector* av = (g_bsOffAccel > 0 && !IsBadReadPtr(p + g_bsOffAccel, 12)) ? (FVector*)(p + g_bsOffAccel) : nullptr;
    const V3 A = av ? v3(av->X, av->Y, av->Z) : v3(0, 0, 0);
    const float acc = len(A);
    const float mx = (g_bsOffMax > 0 && !IsBadReadPtr(p + g_bsOffMax, 4)) ? *(const float*)(p + g_bsOffMax) : -1.0f;
    const int factor = (g_bsOffFactor > 0 && !IsBadReadPtr(p + g_bsOffFactor, 4)) ? *(const int*)(p + g_bsOffFactor) : -1;
    if (!(sp == sp) || !(acc == acc) || !(sp < 1e6f) || !(acc < 1e9f)) return;
    const bool going = sp > 1.0f, pushed = acc > 1.0f;
    if (!going && !pushed) {                             // neither moving nor being sped up yet: nothing to go by - looked at
        if (++b.sendLooks < 4) b.sent = false;           // again the next few frames (its script may give it its push later)
        return;
    }
    V3 dir = going ? v3(v->X / sp, v->Y / sp, v->Z / sp) : mul(A, 1.0f / acc);
    // Its way. "Shots straight down the barrel" turned it as it was made, before the game's script gave it its speed -
    // from the way it faces, it's taken. Checked here, a frame on: one flying another way than it was turned to face
    // (the script took its way from somewhere else) is set along it now, its acceleration with it.
    const float faceLen = len(b.face);
    if (b.turned && g_cfg.shotsDownBarrel && faceLen > 0.9f && faceLen < 1.1f) {
        const float off = AngDeg(dir, b.face);
        if (off > 0.3f) {
            dir = b.face;
            if (going) { v->X = dir.x * sp; v->Y = dir.y * sp; v->Z = dir.z * sp; }
            if (pushed && av) { av->X = dir.x * acc; av->Y = dir.y * acc; av->Z = dir.z * acc; }
        }
        if (g_wayLogs < 4) {
            ++g_wayLogs;
            if (off > 0.3f) Log("Shots: '%s' was flying %.1f deg off the way it was turned to face (the game's script takes its way from "
                                "elsewhere) - set along the barrel now, a frame on", b.cls, off);
            else Log("Shots: '%s' flies the way it was turned to face (%.2f deg off it) - straight down the barrel", b.cls, off);
        }
    }
    // Its speed.
    if (!g_cfg.boltFullSpeed) return;
    const char* why = nullptr;
    if (!(full > 100.0f && full < 100000.0f)) why = "its speed can't be read";
    else if (sp >= full * 0.95f) why = "at its full speed already";
    else if (!pushed) why = "the game isn't speeding it up";             // (meant to go as it goes)
    if (why) {
        if (g_sendLogs < 3) { ++g_sendLogs; Log("Bolts: '%s' left at %.0f units/s, its full speed %.0f - left as it is (%s)", b.cls, sp, full, why); }
        return;
    }
    v->X = dir.x * full; v->Y = dir.y * full; v->Z = dir.z * full;
    if (g_sendLogs < 4) {
        ++g_sendLogs;
        Log("Bolts: '%s' sent off at its full speed, %.0f units/s - it was going %.0f, the game speeding it up by %.0f units/s each "
            "second (AccelFactor %d) towards %.0f (MaxSpeed)", b.cls, full, sp, acc, factor, mx);
    }
}
// Bolts drawn from your gun (BoltFromGun, v156). A bolt doesn't take your speed: it flies from where your gun was as
// you fired, so as you strafe it's left behind - the long streak the game draws reaches back to that spot, a hand's
// breadth or more beside the gun you now hold, and looked to come from there (from "the original character model").
// Only as it's drawn, each bolt - and its effect - is moved by as far as you've moved since you fired it: it shows
// leaving the gun you hold, and over its next few metres (kBoltEase) it eases onto its own path. Where it really is, and
// what it hits, is the game's: each is put back right after the frame is drawn (Motion_BoltsAfterDraw).
static const float  kBoltEase = 500.0f;           // units out past where it's first shown, by which it's on its own path
static const float  kBoltFollowMaxMove = 150.0f;  // (moved further than that since it was fired - a jump: left as it is)
static const double kBoltFollowMaxS = 0.6;
struct BoltMoved { void* obj; FVector was; };
static BoltMoved g_boltMoved[48];
static int g_nBoltMoved = 0, g_followLogs = 0;
static void BoltDrawMoved(void* a, const V3& by, int offLoc)
{
    if (!a || !UE2_IsLive(a) || IsBadReadPtr((uint8_t*)a + offLoc, 12)) return;
    if (g_nBoltMoved >= (int)(sizeof(g_boltMoved) / sizeof(g_boltMoved[0]))) return;
    for (int i = 0; i < g_nBoltMoved; ++i) if (g_boltMoved[i].obj == a) return;     // (once each)
    FVector* L = (FVector*)((uint8_t*)a + offLoc);
    g_boltMoved[g_nBoltMoved].obj = a; g_boltMoved[g_nBoltMoved].was = *L; ++g_nBoltMoved;
    L->X += by.x; L->Y += by.y; L->Z += by.z;
}
// The effect's particles. An emitter whose particles are kept relative to it (ParticleEmitter.CoordinateSystem 1) is
// drawn through its actor's place as it is when it's drawn (USpriteEmitter::RenderParticles asks the actor for its
// LocalToWorld there and then): moving the actor moves them. One whose particles are kept in the world (0, or 2) is
// drawn from the particles' own places: those are moved, each back after the frame. The engine's particles
// (ParticleEmitter.Particles, the first ActiveParticles of them, 184 bytes each - their place first, bit 0 of their
// flags at +172 for one in use: as its own drawing code reads them); checked against the emitter's place the first time,
// and left alone for good if they aren't where that says they should be.
static const int kParticleSize = 184, kParticleFlags = 172;
struct PartMoved { void* emitter; uint8_t* data; int idx; FVector was; };
static PartMoved g_partMoved[96];
static int g_nPartMoved = 0, g_partState = 0;       // state: 0 not checked yet, 1 as expected, -1 not (never touched)
static int g_offPParts = -2, g_offPActive = -1, g_offPCoord = -1;
static void BoltFxCoords(void* fx, char* out, size_t n)   // for the log: each emitter's coordinate system
{
    if (n) out[0] = 0;
    if (g_offPParts == -2) { g_offPParts = OffIn("ParticleEmitter", "Particles"); g_offPActive = OffIn("ParticleEmitter", "ActiveParticles");
                             g_offPCoord = OffIn("ParticleEmitter", "CoordinateSystem"); }
    if (!fx || g_offEmitters < 0 || g_offPCoord < 0 || IsBadReadPtr((uint8_t*)fx + g_offEmitters, 8)) return;
    void** data = *(void***)((uint8_t*)fx + g_offEmitters);
    const int cnt = *(int*)((uint8_t*)fx + g_offEmitters + 4) & 0x1FFFFFFF;
    if (!data || cnt <= 0 || cnt > 32 || IsBadReadPtr(data, cnt * 4)) return;
    size_t l = 0;
    for (int i = 0; i < cnt && i < 6 && l + 4 < n; ++i) {
        uint8_t* e = (uint8_t*)data[i];
        if (e && UE2_IsLive(e) && !IsBadReadPtr(e + g_offPCoord, 1)) l += snprintf(out + l, n - l, "%s%d", l ? " " : "", (int)e[g_offPCoord]);
    }
}
static void BoltFxParticlesMoved(void* fx, const V3& by, int offLoc)
{
    if (g_partState < 0 || !fx || !UE2_IsLive(fx) || g_offEmitters < 0 || IsBadReadPtr((uint8_t*)fx + g_offEmitters, 8)) return;
    if (g_offPParts == -2) { g_offPParts = OffIn("ParticleEmitter", "Particles"); g_offPActive = OffIn("ParticleEmitter", "ActiveParticles");
                             g_offPCoord = OffIn("ParticleEmitter", "CoordinateSystem"); }
    if (g_offPParts <= 0 || g_offPActive <= 0 || g_offPCoord <= 0 || IsBadReadPtr((uint8_t*)fx + offLoc, 12)) return;
    const FVector at = *(const FVector*)((uint8_t*)fx + offLoc);      // (the emitter's own place, as it really is)
    void** data = *(void***)((uint8_t*)fx + g_offEmitters);
    const int cnt = *(int*)((uint8_t*)fx + g_offEmitters + 4) & 0x1FFFFFFF;
    if (!data || cnt <= 0 || cnt > 32 || IsBadReadPtr(data, cnt * 4)) return;
    for (int i = 0; i < cnt; ++i) {
        uint8_t* e = (uint8_t*)data[i];
        if (!e || !UE2_IsLive(e) || IsBadReadPtr(e + g_offPCoord, 1) || IsBadReadPtr(e + g_offPParts, 8) || IsBadReadPtr(e + g_offPActive, 4)) continue;
        if (e[g_offPCoord] == 1) continue;                            // (kept relative to its actor: moved with it)
        uint8_t* parts = *(uint8_t**)(e + g_offPParts);
        const int num = *(int*)(e + g_offPParts + 4) & 0x1FFFFFFF;
        int active = *(int*)(e + g_offPActive);
        if (!parts || num <= 0 || active <= 0) continue;
        if (active > num) active = num;
        if (active > 16) continue;                                    // (a bolt's own few; a long trail's are left, all of them)
        if (IsBadWritePtr(parts, active * kParticleSize)) continue;
        for (int k = 0; k < active; ++k) {
            uint8_t* pp = parts + k * kParticleSize;
            if (!(*(uint32_t*)(pp + kParticleFlags) & 1)) continue;   // (not in use)
            FVector* L = (FVector*)pp;
            const bool finite = L->X == L->X && L->Y == L->Y && L->Z == L->Z;
            const float far2 = finite ? (L->X - at.X) * (L->X - at.X) + (L->Y - at.Y) * (L->Y - at.Y) + (L->Z - at.Z) * (L->Z - at.Z) : 1e30f;
            if (g_partState == 0) {                                   // the first one ever: is it where a particle kept in
                g_partState = far2 < 3000.0f * 3000.0f ? 1 : -1;      // the world would be - near its emitter?
                Log(g_partState > 0 ? "Bolts: an effect with particles kept in the world (not relative to it) - they're moved with the bolt as it's "
                                      "drawn (the first %.0f units from its emitter)"
                                    : "Bolts: an effect's particles aren't where the engine's layout says (the first %.0f units from its emitter) - "
                                      "left alone; only effects whose particles are kept relative to them are drawn from your gun",
                    sqrtf(far2));
                if (g_partState < 0) return;
            }
            if (!(far2 < 6000.0f * 6000.0f) || g_nPartMoved >= (int)(sizeof(g_partMoved) / sizeof(g_partMoved[0]))) continue;
            PartMoved& m = g_partMoved[g_nPartMoved++];
            m.emitter = e; m.data = parts; m.idx = k; m.was = *L;
            L->X += by.x; L->Y += by.y; L->Z += by.z;
        }
    }
}
void Motion_BoltsAfterDraw()                         // (ue2.cpp hkDraw, after both eyes): each back where it really is
{
    for (int i = 0; i < g_nPartMoved; ++i) {
        const PartMoved& m = g_partMoved[i];
        uint8_t* e = (uint8_t*)m.emitter;
        if (!UE2_IsLive(e) || g_offPParts <= 0 || IsBadReadPtr(e + g_offPParts, 8)) continue;
        if (*(uint8_t**)(e + g_offPParts) != m.data || (*(int*)(e + g_offPParts + 4) & 0x1FFFFFFF) <= m.idx) continue;   // (its particles
        uint8_t* pp = m.data + m.idx * kParticleSize;                                                                    //  made anew)
        if (!IsBadWritePtr(pp, 12)) *(FVector*)pp = m.was;
    }
    g_nPartMoved = 0;
    if (!g_nBoltMoved) return;
    int offLoc, offRot;
    if (UE2_ActorOffsets(offLoc, offRot))
        for (int i = 0; i < g_nBoltMoved; ++i) {
            void* a = g_boltMoved[i].obj;
            if (UE2_IsLive(a) && !IsBadReadPtr((uint8_t*)a + offLoc, 12)) *(FVector*)((uint8_t*)a + offLoc) = g_boltMoved[i].was;
        }
    g_nBoltMoved = 0;
}
// Before the frame is drawn (ue2.cpp hkDraw, after PumpInput - the left pistol's shots are made there): each bolt still
// hidden that's now as far out of the muzzle as its effect reaches back - or gone, or a quarter of a second old - is let
// go; any effect a shot has by now (its own came in PostBeginPlay) is hidden with it.
void Motion_BoltsBeforeDraw()
{
    if (!g_nBolts) return;
    if (g_boltsGen != UE2_ObjectsGen()) { g_boltsGen = UE2_ObjectsGen(); g_nBolts = 0; g_nHid = 0; return; }   // (a level gone,
                                                                                                                 //  its actors with it)
    const double now = NowSec();
    const float share = g_cfg.boltHide * 0.01f;
    int offLoc, offRot; const bool locs = UE2_ActorOffsets(offLoc, offRot);
    void* pawn = g_viewActor; V3 pawnAt = v3(0, 0, 0);   // (where you are now: what you've moved since each was fired)
    const bool pawnOk = g_cfg.boltFromGun && locs && BoltRef(pawn, offLoc, pawnAt);
    int keep = 0;
    for (int i = 0; i < g_nBolts; ++i) {
        HiddenBolt b = g_bolts[i];
        char pc[64] = "";                               // (still that shot - not another object in its place)
        const bool alive = UE2_IsLive(b.proj) && UE2_ClassName(b.proj, pc, sizeof(pc)) && strcmp(pc, b.cls) == 0;
        void* fx = nullptr;
        if (alive && g_offPFX >= 0 && !IsBadReadPtr((uint8_t*)b.proj + g_offPFX, 4)) fx = *(void**)((uint8_t*)b.proj + g_offPFX);
        if (fx && (!UE2_IsLive(fx) || fx == b.proj)) fx = nullptr;
        if (fx != b.fx) {                               // its effect came (or changed): the one before let go
            if (b.fx && b.fxHid) HideUnref(b.fx, UE2_IsLive(b.fx));
            b.fx = fx; b.fxHid = false; b.reach = 0.0f;
        }
        if (b.fx && !(b.reach > 0.0f)) b.reach = BoltReach(b.fx);
        const float reach = b.reach > 1.0f ? b.reach : kBoltReachDefault;
        const bool locOk = alive && locs && !IsBadReadPtr((uint8_t*)b.proj + offLoc, 12);
        if (alive) BoltSend(b);                         // (at its full speed from here)
        if (locOk && b.pathLog && b.pathN < 14) {       // its first frames, for the log: how far it went each frame
            const FVector& L0 = *(const FVector*)((uint8_t*)b.proj + offLoc);
            const V3 cur = v3(L0.X, L0.Y, L0.Z);
            b.path[b.pathN++] = len(sub(cur, b.last));
            b.last = cur;
        }
        if (b.pathLog && (b.pathN >= 14 || !alive)) {
            b.pathLog = false;
            char pth[200] = "";
            size_t lp = 0;
            for (int k = 0; k < b.pathN && lp < sizeof(pth) - 8; ++k) lp += snprintf(pth + lp, sizeof(pth) - lp, " %.0f", b.path[k]);
            const V3 went = sub(b.last, b.at);              // (which way it really flew, against the way it faced as it was made)
            char way[96] = "";
            if (len(went) > 40.0f && len(b.face) > 0.9f) snprintf(way, sizeof(way), "; it flew %.2f deg off the way it faced as it was made%s",
                                                                 AngDeg(norm(went), b.face), b.turned ? " (turned onto the barrel)" : "");
            Log("Bolts: '%s' frame by frame - units it went each frame:%s%s%s", b.cls, pth, alive ? "" : " (then gone)", way);
        }
        float out = -1.0f;                              // how far it is from the muzzle it left
        if (locOk) {
            const FVector& L = *(const FVector*)((uint8_t*)b.proj + offLoc); out = len(sub(v3(L.X, L.Y, L.Z), b.at));
        }
        const double age = now - b.t0;
        const bool show = !alive || !(share > 0.0f) || age >= kBoltMaxHideS || out >= reach * share;
        bool follow = false;                            // (drawn moved with you, this frame)
        if (show && alive && locOk && pawnOk && b.pawn == pawn && age < kBoltFollowMaxS) {
            const V3 moved = sub(pawnAt, b.pawn0);
            const float m = len(moved);
            const float from = share > 0.0f ? reach * share : 0.0f;       // (where it's first shown)
            const float t = (out - from) / kBoltEase;
            const float w = t <= 0.0f ? 1.0f : t >= 1.0f ? 0.0f : 1.0f - t * t * (3.0f - 2.0f * t);
            if (w > 0.0f && m < kBoltFollowMaxMove) {
                follow = true;
                if (m > 0.25f) {
                    const V3 by = mul(moved, w);
                    BoltDrawMoved(b.proj, by, offLoc);
                    if (b.fx) {
                        BoltFxParticlesMoved(b.fx, by, offLoc);          // (before its actor: against where that really is)
                        BoltDrawMoved(b.fx, by, offLoc);
                    }
                    if (!b.followLogged && m > 4.0f && g_followLogs < 4) {
                        b.followLogged = true; ++g_followLogs;
                        char cs[48]; BoltFxCoords(b.fx, cs, sizeof(cs));
                        Log("Bolts: '%s' drawn from your gun - you'd moved %.0f units since you fired it (%.0f ms ago); drawn %.0f units "
                            "over, %.0f units out of the muzzle, onto its own path %.0f units further (its effect's emitters keep their "
                            "particles %s: 1 relative to it, 0 in the world)", b.cls, m, age * 1000.0, len(by), out,
                            from + kBoltEase - out, cs[0] ? cs : "?");
                    }
                }
            }
        }
        if (show) {                                     // out of the barrel (or gone): drawn
            if (b.projHid) { HideUnref(b.proj, alive); b.projHid = false; }
            if (b.fx && b.fxHid) { HideUnref(b.fx, UE2_IsLive(b.fx)); b.fxHid = false; }
            if (!b.shown && share > 0.0f && g_boltLogs < 8) {
                ++g_boltLogs;
                if (alive) Log("Bolts: '%s' shown %.0f units out of the muzzle, %.0f ms and %d frames after it was fired - its effect reaches %.0f units "
                               "each way%s%s", b.cls, out, age * 1000.0, b.frames, reach, b.reach > 1.0f ? "" : b.fx ? " (taken: its size unread)" : " (taken: no effect of its own)",
                               age >= kBoltMaxHideS && out < reach * share ? " - shown at the time limit" : "");
                else Log("Bolts: '%s' was gone %.0f ms after it was fired, still hidden (%d frames) - it hit something right in front of the gun",
                         b.cls, age * 1000.0, b.frames);
            }
            b.shown = true;
            if (!alive || (!b.pathLog && !follow)) continue;   // (done with - or still drawn from your gun, or followed for the log)
        } else {
            if (!b.projHid) { HideRef(b.proj); b.projHid = true; }
            if (b.fx && !b.fxHid) { HideRef(b.fx); b.fxHid = true; }
            ++b.frames;
        }
        g_bolts[keep++] = b;
    }
    g_nBolts = keep;
}
// ---- the game's muzzle flash, at the gun in your hand. The first-person gun carries its flash (Weapon.MuzzleClass,
// spawned as Weapon.MuzzleFlash on its MuzzleBone): an effect in the world, where the flat game's gun is - in front of
// your eyes and below. RCVR draws the gun in your hand instead, so the flash showed away from its barrel (v152 and
// before). Now, before each eye is drawn (ue2.cpp DrawFrame: the game puts it back on its bone as it draws its gun),
// once more after the frame (so what it makes in the next tick starts there) and as one is spawned, it's put at the
// muzzle of the gun you see, facing down its barrel. The third-person gun's own (WeaponAttachment.MuzzleFlash) too.
static int g_offWMuzFX = -2, g_offWMuzCls = -1, g_offAMuzFX = -1, g_offAMuzCls = -1, g_offWBreech = -1, g_offCoordSys = -1;
static int g_flashLogs = 0;
static void FlashOffsets()
{
    if (g_offWMuzFX != -2) return;
    g_offWMuzFX = OffIn("Weapon", "MuzzleFlash"); g_offWMuzCls = OffIn("Weapon", "MuzzleClass");
    g_offAMuzFX = OffIn("WeaponAttachment", "MuzzleFlash"); g_offAMuzCls = OffIn("WeaponAttachment", "MuzzleClass");
    g_offWBreech = OffIn("Weapon", "BreechEffect"); g_offCoordSys = OffIn("ParticleEmitter", "CoordinateSystem");
    Log("Muzzle flash: Weapon.MuzzleFlash %s, MuzzleClass %s; WeaponAttachment.MuzzleFlash %s - put at the muzzle of the gun in your hand",
        g_offWMuzFX >= 0 ? "found" : "NOT found", g_offWMuzCls >= 0 ? "found" : "not found", g_offAMuzFX >= 0 ? "found" : "not found");
}
static bool FlashesWanted()
{
    return Motion_Active() && !VR_InScreenMode() && !Turret_Active() && !g_scriptedNow && Holster_GunOut() && g_weaponActor &&
           GetTickCount() - g_weaponSeenMs < 300;
}
static bool FlashPose(int hand, V3& at, FRotator& rot) // the muzzle of the gun in that hand (1 the gun hand, 0 the second
{                                                      // pistol), and down its barrel
    WeaponCfg* w = DrawnCfg();
    V3 F, R, U;
    if (!w || (hand != 1 && !g_hand[0].grip.valid) || !GunFrameAxes(w, hand, true, F, R, U)) return false;
    const V3 Fw = ToWorldDir(F), Uw = ToWorldDir(U);
    if (!DrawnMuzzle(hand, at)) at = add(ToWorldPos(g_hand[hand].grip.pos), mul(Fw, MuzzleFwd()));
    rot = RotFromAxes(Fw, Uw);
    return true;
}
static void PutFlash(void* fx, const V3& at, const FRotator& rot, int offLoc, int offRot, const char* whose)
{
    if (!fx || !UE2_IsLive(fx) || IsBadReadPtr((uint8_t*)fx + offLoc, 12) || IsBadReadPtr((uint8_t*)fx + offRot, 12)) return;
    FVector& L = *(FVector*)((uint8_t*)fx + offLoc);
    if (g_flashLogs < 6) {                               // (each flash's first time: what it is, how far off it was)
        static void* seen[6]; bool known = false;
        for (int i = 0; i < g_flashLogs; ++i) known = known || seen[i] == fx;
        if (!known) {
            seen[g_flashLogs++] = fx;
            char fc[96] = "?"; UE2_ClassName(fx, fc, sizeof(fc));
            char cs[64] = "";                            // (its emitters' coordinate system: 1 = moves with it)
            if (g_offCoordSys >= 0) {
                static int oEm = -2; if (oEm == -2) oEm = OffIn("Emitter", "Emitters");
                if (oEm >= 0 && !IsBadReadPtr((uint8_t*)fx + oEm, 8)) {
                    void** data = *(void***)((uint8_t*)fx + oEm); int n = *(int*)((uint8_t*)fx + oEm + 4);
                    if (data && n > 0 && n <= 16 && !IsBadReadPtr(data, n * 4)) {
                        size_t l = 0; l += snprintf(cs + l, sizeof(cs) - l, ", its emitters' coordinates");
                        for (int i = 0; i < n && i < 6 && l < sizeof(cs) - 4; ++i) {
                            uint8_t* e = (uint8_t*)data[i];
                            if (e && UE2_IsLive(e) && !IsBadReadPtr(e + g_offCoordSys, 1)) l += snprintf(cs + l, sizeof(cs) - l, " %d", (int)e[g_offCoordSys]);
                        }
                    }
                }
            }
            Log("Muzzle flash: '%s' (%s) put at the muzzle of the gun in your hand - it was %.0f units from it%s",
                fc, whose, len(sub(v3(L.X, L.Y, L.Z), at)), cs);
        }
    }
    L.X = at.x; L.Y = at.y; L.Z = at.z;
    *(FRotator*)((uint8_t*)fx + offRot) = rot;
}
// ---- the second pistol's muzzle flash (dual wielding). The game's flash belongs to its own gun (Weapon.MuzzleClass,
// made and set off as that gun fires); the left pistol's shots are RCVR's (Ammunition.DoFire), which make only the bolt -
// so it had no flash of the game's (v153 and before: only RCVR's faint glow). Now each left shot makes that same effect
// (the first-person gun's - or its third-person model's, if that's the one drawn for you) at the left pistol's muzzle,
// owned as the game's own is (so it's drawn for you as that one is), and keeps it there,
// down that barrel, as your hand moves (its particles move with it) until it's done. One that doesn't take itself away
// when it's done is taken away after 2 seconds (from the game tick) - one whose emitters keep on making particles (that
// the game must stop itself) after 0.1 s, a flash's length. An emitter isn't set off until it's the flash's own: just
// spawned, its emitters can still be its class's shared ones, and setting those off would change every flash after it.
struct LeftFlash { void* fx; void* cls; double t0; float keep; bool own, trig; };   // own: RCVR takes it away (it doesn't
                                                                                    // itself); trig: still to be set off
static const int kMaxLeftFlash = 32;
static const double kLeftFlashKeep = 2.0, kLeftFlashLoopKeep = 0.1;
static LeftFlash g_lfx[kMaxLeftFlash];
static int g_nLfx = 0;
static LeftFlash g_lfxKill[8];                         // (pushed out of the list early - more shots than it holds: taken
static int g_nLfxKill = 0;                             //  away in the next game tick)
static unsigned g_lfxGen = 0;
static bool g_lfxSpawning = false;                     // (Motion_EffectSpawned: that one isn't the right gun's)
static int g_flashOwnerKind[2] = { -1, -1 };          // the game's own flashes' Owners ([0] the first-person gun's, [1] its
                                                       // third-person model's): -1 not seen, 0 none, 1 that gun, 2 you
static int g_flashDrawn[2] = { -1, -1 };               // ...and whether each is drawn for you (-1 not seen yet)
// The emitters' settings that decide how a flash shows (looked up by name; -1 = not in this engine).
static struct EmitterProps {
    bool init; int emitters, owner, sotr, maxp; int ad, del, hid, onlyOwn, ownNo, dis, td, rot, resp;
    uint32_t mad, mdel, mhid, monlyOwn, mownNo, mdis, mtd, mrot, mresp;
} g_ep = {};
static void EmitterPropsInit()
{
    if (g_ep.init) return;
    g_ep.init = true;
    g_ep.emitters = OffIn("Emitter", "Emitters"); g_ep.owner = OffIn("Actor", "Owner");
    g_ep.sotr = OffIn("ParticleEmitter", "SpawnOnTriggerRange"); g_ep.maxp = OffIn("ParticleEmitter", "MaxParticles");
    auto b = [](const char* c, const char* n, int& o, uint32_t& m) { if (!UE2_BoolProp(c, n, o, m) || o < 0x28 || o >= 0x2000) { o = -1; m = 0; } };
    b("Emitter", "AutoDestroy", g_ep.ad, g_ep.mad);            b("Actor", "bDeleteMe", g_ep.del, g_ep.mdel);
    b("Actor", "bHidden", g_ep.hid, g_ep.mhid);
    b("Actor", "bOnlyOwnerSee", g_ep.onlyOwn, g_ep.monlyOwn);  b("Actor", "bOwnerNoSee", g_ep.ownNo, g_ep.mownNo);
    b("ParticleEmitter", "Disabled", g_ep.dis, g_ep.mdis);     b("ParticleEmitter", "TriggerDisabled", g_ep.td, g_ep.mtd);
    b("ParticleEmitter", "ResetOnTrigger", g_ep.rot, g_ep.mrot); b("ParticleEmitter", "RespawnDeadParticles", g_ep.resp, g_ep.mresp);
}
static int RdBit(void* o, int off, uint32_t m)         // a bool property: 1 / 0, or -1 (not known)
{
    if (!o || off < 0 || !m || IsBadReadPtr((uint8_t*)o + off, 4)) return -1;
    return (*(uint32_t*)((uint8_t*)o + off) & m) ? 1 : 0;
}
static int FlashEmitters(void* fx, void** out, int maxN) // its emitters (Emitter.Emitters)
{
    if (!fx || g_ep.emitters < 0 || IsBadReadPtr((uint8_t*)fx + g_ep.emitters, 8)) return 0;
    void** data = *(void***)((uint8_t*)fx + g_ep.emitters); int n = *(int*)((uint8_t*)fx + g_ep.emitters + 4);
    if (!data || n <= 0 || n > 32 || IsBadReadPtr(data, n * 4)) return 0;
    int k = 0;
    for (int i = 0; i < n && k < maxN; ++i) if (data[i] && UE2_IsLive(data[i])) out[k++] = data[i];
    return k;
}
// Whether a flash just made has to be set off to show: an emitter of it that waits for that (switched off until then, or
// making its particles only then). One that plays as it's made isn't set off (that can switch an emitter off instead).
static bool FlashOwnEmitters(void* fx)                 // its emitters are its own (made for it), not its class's
{
    void* e[16]; const int n = FlashEmitters(fx, e, 16);
    for (int i = 0; i < n; ++i) if (IsBadReadPtr((uint8_t*)e[i] + 0x18, 4) || *(void**)((uint8_t*)e[i] + 0x18) != fx) return false;
    return n > 0;                                      // (UObject.Outer: the flash itself once they're its own)
}
static bool FlashLoops(void* fx)                       // an emitter of it keeps on making particles (RespawnDeadParticles)
{
    void* e[16]; const int n = FlashEmitters(fx, e, 16);
    for (int i = 0; i < n; ++i) if (RdBit(e[i], g_ep.resp, g_ep.mresp) == 1) return true;
    return false;
}
static bool FlashTrigger(void* fx)                     // Emitter.Trigger(Other, EventInstigator), as the game sets one off
{
    struct { void* other; void* inst; uint8_t pad[16]; } tp = {}; tp.other = g_weaponActor; tp.inst = g_viewActor;
    return UE2_CallFunction(fx, "Trigger", &tp);
}
static int FlashNeedsTrigger(void* fx)                 // 1 yes, 0 no, -1 not known (not set off)
{
    void* e[16]; int n = FlashEmitters(fx, e, 16), known = 0;
    for (int i = 0; i < n; ++i) {
        const int td = RdBit(e[i], g_ep.td, g_ep.mtd), dis = RdBit(e[i], g_ep.dis, g_ep.mdis);
        float sot = 0.0f;
        if (g_ep.sotr >= 0 && !IsBadReadPtr((uint8_t*)e[i] + g_ep.sotr, 8)) sot = *(float*)((uint8_t*)e[i] + g_ep.sotr + 4);
        if (td < 0) continue;
        ++known;
        if (td == 0 && (dis == 1 || sot > 0.0f)) return 1;
    }
    return known ? 0 : -1;
}
static void* ActorOwner(void* a)
{
    return (a && g_ep.owner >= 0 && UE2_IsLive(a) && !IsBadReadPtr((uint8_t*)a + g_ep.owner, 4)) ? *(void**)((uint8_t*)a + g_ep.owner) : nullptr;
}
static int FlashDrawnForYou(void* fx)                  // the engine draws it in your view: 1 / 0, -1 not known
{
    const int hid = RdBit(fx, g_ep.hid, g_ep.mhid), only = RdBit(fx, g_ep.onlyOwn, g_ep.monlyOwn), no = RdBit(fx, g_ep.ownNo, g_ep.mownNo);
    if (hid < 0) return -1;
    if (hid == 1) return 0;
    bool yours = false;                                // (owned by you: you, your controller, or something of theirs)
    void* o = fx;
    for (int i = 0; i < 6 && o && !yours; ++i) { yours = o == g_viewActor || o == g_lastPC; o = ActorOwner(o); }
    if (only == 1 && !yours) return 0;
    if (no == 1 && yours) return 0;
    return 1;
}
static int OwnerKind(void* fx, void* gun)              // whose it is: 0 no one's, 1 that gun's, 2 yours
{
    void* ow = ActorOwner(fx);
    (void)gun;                                         // (anything else's: taken as that gun's)
    return !ow ? 0 : ow == g_viewActor || ow == g_lastPC ? 2 : 1;
}
static void FlashDescribe(void* fx, char* d, size_t cap)   // (the log: what decides how - and for whom - it shows)
{
    size_t l = 0; d[0] = 0;
    auto yn = [](int v) { return v < 0 ? "?" : v ? "yes" : "no"; };
    void* ow = g_ep.owner >= 0 && !IsBadReadPtr((uint8_t*)fx + g_ep.owner, 4) ? *(void**)((uint8_t*)fx + g_ep.owner) : nullptr;
    char oc[64] = "none"; if (ow) UE2_ClassName(ow, oc, sizeof(oc));
    l += snprintf(d + l, cap - l, "owner %s, drawn for you %s (hidden %s, only its owner sees it %s, its owner doesn't %s), takes "
                  "itself away when done %s", oc, yn(FlashDrawnForYou(fx)), yn(RdBit(fx, g_ep.hid, g_ep.mhid)),
                  yn(RdBit(fx, g_ep.onlyOwn, g_ep.monlyOwn)), yn(RdBit(fx, g_ep.ownNo, g_ep.mownNo)), yn(RdBit(fx, g_ep.ad, g_ep.mad)));
    void* e[16]; int n = FlashEmitters(fx, e, 16);
    l += snprintf(d + l, cap - l, "; %d emitters (off / ignores triggers / restarts when set off / particles when set off / keeps "
                  "making them / max):", n);
    for (int i = 0; i < n && i < 6 && l + 48 < cap; ++i) {
        float sot = g_ep.sotr >= 0 && !IsBadReadPtr((uint8_t*)e[i] + g_ep.sotr, 8) ? *(float*)((uint8_t*)e[i] + g_ep.sotr + 4) : -1.0f;
        int mx = g_ep.maxp >= 0 && !IsBadReadPtr((uint8_t*)e[i] + g_ep.maxp, 4) ? *(int*)((uint8_t*)e[i] + g_ep.maxp) : -1;
        l += snprintf(d + l, cap - l, " [%s %s %s %.0f %s %d]", yn(RdBit(e[i], g_ep.dis, g_ep.mdis)), yn(RdBit(e[i], g_ep.td, g_ep.mtd)),
                      yn(RdBit(e[i], g_ep.rot, g_ep.mrot)), sot, yn(RdBit(e[i], g_ep.resp, g_ep.mresp)), mx);
    }
}
static bool LeftFlashOK(const LeftFlash& f)            // still that flash (not gone, nor another object where it was)
{
    if (!f.fx || !UE2_IsLive(f.fx) || IsBadReadPtr((uint8_t*)f.fx + 0x24, 4) || *(void**)((uint8_t*)f.fx + 0x24) != f.cls) return false;
    return RdBit(f.fx, g_ep.del, g_ep.mdel) != 1;      // (not destroyed: bDeleteMe)
}
static void LeftFlashForget(void* a)                   // a new actor where one was: that one is gone
{
    int keep = 0;
    for (int i = 0; i < g_nLfx; ++i) if (g_lfx[i].fx != a) g_lfx[keep++] = g_lfx[i];
    g_nLfx = keep;
    keep = 0;
    for (int i = 0; i < g_nLfxKill; ++i) if (g_lfxKill[i].fx != a) g_lfxKill[keep++] = g_lfxKill[i];
    g_nLfxKill = keep;
}
// A left shot (DualUpdate, straight after its DoFire - where its bolt was made): its flash, at its muzzle - the game's
// flash for the pistol that's drawn for you (the first-person gun's, or its third-person model's; both if both are).
static void LeftFlashFire(const V3& at, const V3& Fw, const V3& Uw)
{
    FlashOffsets(); EmitterPropsInit();
    if (g_lfxGen != UE2_ObjectsGen()) { g_lfxGen = UE2_ObjectsGen(); g_nLfx = 0; g_nLfxKill = 0; }
    void* w = g_weaponActor;
    void* tp = g_tpActor && UE2_IsLive(g_tpActor) ? g_tpActor : nullptr;
    void* cl[2] = { nullptr, nullptr };
    if (w && g_offWMuzCls >= 0 && !IsBadReadPtr((uint8_t*)w + g_offWMuzCls, 4)) cl[0] = *(void**)((uint8_t*)w + g_offWMuzCls);
    if (tp && g_offAMuzCls >= 0 && !IsBadReadPtr((uint8_t*)tp + g_offAMuzCls, 4)) cl[1] = *(void**)((uint8_t*)tp + g_offAMuzCls);
    for (int k = 0; k < 2; ++k) if (cl[k] && !UE2_IsLive(cl[k])) cl[k] = nullptr;
    bool want[2] = { cl[0] && g_flashDrawn[0] != 0, cl[1] && cl[1] != cl[0] && g_flashDrawn[1] == 1 };
    if (!want[0] && !want[1]) want[0] = cl[0] != nullptr;   // (neither known to be drawn: the first-person gun's)
    if (!want[0] && !want[1]) want[1] = cl[1] != nullptr;
    static int logs = 0;
    if (!want[0] && !want[1]) {
        if (logs++ < 2) Log("Muzzle flash: the left pistol gets none - the pistol has no flash of its own (Weapon.MuzzleClass)");
        return;
    }
    const FVector loc = { at.x, at.y, at.z };
    const FRotator rot = RotFromAxes(Fw, Uw);
    for (int k = 0; k < 2; ++k) {
        if (!want[k]) continue;
        void* gun = k ? tp : w;
        void* owner = g_flashOwnerKind[k] == 0 ? nullptr : g_flashOwnerKind[k] == 2 ? g_viewActor : gun;   // (as the game's
        g_lfxSpawning = true;                                                                               //  own is; not seen
        void* fx = UE2_Spawn(w, cl[k], loc, rot, owner);                                                    //  yet: that gun's)
        g_lfxSpawning = false;
        if (!fx) { if (logs++ < 3) Log("Muzzle flash: the left pistol's NOT made (the game refused to spawn it)"); continue; }
        LeftFlashForget(fx);                           // (an older one where this one now is: gone)
        const bool wait = FlashNeedsTrigger(fx) == 1, ownE = FlashOwnEmitters(fx), loops = FlashLoops(fx);
        bool trigOK = false, trig = wait;
        if (wait && ownE) { trigOK = FlashTrigger(fx); trig = false; }   // (else: once its emitters are its own - LeftFlashSetOff)
        if (g_nLfx == kMaxLeftFlash) {                 // (full: the oldest let go - taken away in the next game tick)
            if (g_lfx[0].own && g_nLfxKill < 8) g_lfxKill[g_nLfxKill++] = g_lfx[0];
            memmove(g_lfx, g_lfx + 1, sizeof(g_lfx[0]) * (kMaxLeftFlash - 1)); --g_nLfx;
        }
        const bool own = loops || RdBit(fx, g_ep.ad, g_ep.mad) != 1 || (wait && !trig && !trigOK);   // (one never set off
        g_lfx[g_nLfx++] = { fx, cl[k], NowSec(), (float)(loops ? kLeftFlashLoopKeep : kLeftFlashKeep), own, trig };  //  may never end)
        if (logs < 3) {
            ++logs;
            char cn[96] = "?", d[512]; UE2_ClassName(fx, cn, sizeof(cn)); FlashDescribe(fx, d, sizeof(d));
            Log("Muzzle flash: the left pistol's '%s' (as the %s gun's) made at its muzzle%s%s%s - %s", cn, k ? "third-person" : "first-person",
                !wait ? "" : !ownE ? ", to be set off once its emitters are its own (they wait for that)" :
                        trigOK ? ", set off (its emitters wait for that)" : ", but its Trigger NOT found (its emitters wait for it)",
                loops ? ", taken away after 0.1 s (its emitters don't stop by themselves)" : "",
                g_flashOwnerKind[k] < 0 ? " (owned by the pistol: the game's own not seen yet)" : "", d);
        }
    }
}
// The ones still to be set off, once their emitters are their own (DualUpdate before each frame is drawn, and the game
// tick): a frame or two after the shot.
static void LeftFlashSetOff()
{
    if (!g_nLfx || g_lfxGen != UE2_ObjectsGen()) return;
    const double now = NowSec();
    static int logs = 0;
    for (int i = 0; i < g_nLfx; ++i) {
        LeftFlash& f = g_lfx[i];
        if (!f.trig) continue;
        if (!LeftFlashOK(f)) { f.trig = false; continue; }
        if (FlashOwnEmitters(f.fx)) {
            f.trig = false;
            const bool ok = FlashTrigger(f.fx);
            if (!ok) f.own = true;                     // (never set off: it may never end by itself)
            if (logs++ < 3) Log("Muzzle flash: the left pistol's flash set off %.0f ms after its shot, once its emitters were its own%s",
                                (now - f.t0) * 1000.0, ok ? "" : " - but its Trigger NOT found");
        } else if (now - f.t0 > 0.25) {
            f.trig = false; f.own = true;
            if (logs++ < 3) Log("Muzzle flash: the left pistol's flash never got emitters of its own - not set off (it may not show)");
        }
    }
}
static void LeftFlashesPlace(int offLoc, int offRot)   // each eye (Motion_FlashesPlace): at the left pistol's muzzle
{
    if (!g_nLfx || g_lfxGen != UE2_ObjectsGen() || !DualActive()) return;
    V3 at; FRotator rot;
    if (!FlashPose(0, at, rot)) return;
    const double now = NowSec();
    for (int i = 0; i < g_nLfx; ++i)
        if (now - g_lfx[i].t0 < g_lfx[i].keep && LeftFlashOK(g_lfx[i])) PutFlash(g_lfx[i].fx, at, rot, offLoc, offRot, "the second pistol's");
}
static void LeftFlash_GameTick()                       // (Motion_PlayerTickPre) the done ones let go - or taken away
{
    if (!g_nLfx && !g_nLfxKill) return;
    if (g_lfxGen != UE2_ObjectsGen()) { g_nLfx = 0; g_nLfxKill = 0; return; }   // (a level gone: its flashes with it)
    for (int i = 0; i < g_nLfxKill; ++i) if (LeftFlashOK(g_lfxKill[i])) UE2_Destroy(g_lfxKill[i].fx);
    g_nLfxKill = 0;
    const double now = NowSec();
    int keep = 0, gone = 0;
    float goneAt = 0.0f;
    static int logs = 0;
    LeftFlashSetOff();
    for (int i = 0; i < g_nLfx; ++i) {
        const LeftFlash f = g_lfx[i];
        if (!LeftFlashOK(f)) continue;                 // (done: it took itself away)
        if (now - f.t0 < f.keep) { g_lfx[keep++] = f; continue; }
        if (f.own && UE2_Destroy(f.fx)) { ++gone; goneAt = f.keep; }   // (else it's left to take itself away)
    }
    g_nLfx = keep;
    if (gone && logs++ < 2) Log("Muzzle flash: the left pistol's flash taken away %.1f s after its shot (it doesn't go by itself)", goneAt);
}
void Motion_FlashesPlace()                             // before each eye is drawn, and after the frame (ue2.cpp)
{
    const bool gun = FlashesWanted();
    if (!gun && !g_nLfx) return;
    FlashOffsets();
    int offLoc, offRot;
    if (!UE2_ActorOffsets(offLoc, offRot)) return;
    V3 at; FRotator rot;
    if (gun && FlashPose(1, at, rot)) {
        void* tp = g_tpActor;
        void* fx[2] = { nullptr, nullptr };
        if (g_offWMuzFX >= 0 && !IsBadReadPtr((uint8_t*)g_weaponActor + g_offWMuzFX, 4)) fx[0] = *(void**)((uint8_t*)g_weaponActor + g_offWMuzFX);
        if (tp && g_offAMuzFX >= 0 && UE2_IsLive(tp) && !IsBadReadPtr((uint8_t*)tp + g_offAMuzFX, 4)) fx[1] = *(void**)((uint8_t*)tp + g_offAMuzFX);
        PutFlash(fx[0], at, rot, offLoc, offRot, "the first-person gun's");
        PutFlash(fx[1], at, rot, offLoc, offRot, "the third-person gun's");
        if (DualMode()) {                              // (dual pistols: which of them the left pistol's should be like)
            EmitterPropsInit();
            for (int k = 0; k < 2; ++k)
                if (fx[k] && UE2_IsLive(fx[k])) { g_flashDrawn[k] = FlashDrawnForYou(fx[k]); g_flashOwnerKind[k] = OwnerKind(fx[k], k ? tp : g_weaponActor); }
        }
    }
    LeftFlashesPlace(offLoc, offRot);
}
// An actor your pawn just spawned that isn't a shot (ue2.cpp: its PreBeginPlay): your gun's muzzle flash starts at the
// muzzle of the gun in your hand, so what it makes first is made there.
void Motion_EffectSpawned(void* a)
{
    if (!a || g_lfxSpawning) return;                   // (the left pistol's own, being made: RCVR puts it at that muzzle)
    if (g_nLfx || g_nLfxKill) LeftFlashForget(a);      // (where one of the left pistol's flashes was: that one is gone)
    if (!FlashesWanted()) return;
    FlashOffsets();
    if (IsBadReadPtr((uint8_t*)a + 0x24, 4)) return;
    void* cls = *(void**)((uint8_t*)a + 0x24);
    void* mc = g_offWMuzCls >= 0 && !IsBadReadPtr((uint8_t*)g_weaponActor + g_offWMuzCls, 4) ? *(void**)((uint8_t*)g_weaponActor + g_offWMuzCls) : nullptr;
    void* tp = g_tpActor;
    void* ac = tp && g_offAMuzCls >= 0 && UE2_IsLive(tp) && !IsBadReadPtr((uint8_t*)tp + g_offAMuzCls, 4) ? *(void**)((uint8_t*)tp + g_offAMuzCls) : nullptr;
    if (!cls || (cls != mc && cls != ac)) return;
    {                                                  // whose it is, and whether it's drawn for you (the left pistol's are
        EmitterPropsInit();                            // made like the one that is)
        const int k = cls == mc ? 0 : 1;
        g_flashOwnerKind[k] = OwnerKind(a, k ? tp : g_weaponActor);
        g_flashDrawn[k] = FlashDrawnForYou(a);
        static void* seen[8]; static int nSeen = 0;
        bool known = false;
        for (int i = 0; i < nSeen; ++i) known = known || seen[i] == cls;
        if (!known && nSeen < 8) {                     // (each gun's flash once: how it's set up to show)
            seen[nSeen++] = cls;
            char cn[96] = "?", d[512]; UE2_ClassName(a, cn, sizeof(cn)); FlashDescribe(a, d, sizeof(d));
            Log("Muzzle flash: the game's '%s' (the %s gun's) - %s", cn, k ? "third-person" : "first-person", d);
        }
    }
    int offLoc, offRot;
    V3 at; FRotator rot;
    if (UE2_ActorOffsets(offLoc, offRot) && FlashPose(1, at, rot)) PutFlash(a, at, rot, offLoc, offRot, "as it was spawned");
}
// ---- your shots straight down the barrel (ShotsDownBarrel, v155). The game aims each of your gun's shots at its own
// target point (Controller.TargetLocation): what a line from your eye along the aim hits - the flat game's crosshair, its
// gun beside the camera firing at what the middle of the screen shows. In VR that line runs from your eye, parallel to the
// barrel and a hand's breadth or more beside it, so each shot left the muzzle aimed across at it: off the barrel - and off
// RCVR's crosshair, which is on the barrel's line - by as much as your eye is beside the barrel, wherever you aimed (some
// 2 to 5 degrees at 10 m, more close by: the logs showed shots up to 4.5 degrees off). Each one is turned onto the barrel
// as it's made (its PreBeginPlay, before it takes its speed from its rotation), by the turn that takes the game's line
// onto the barrel: whatever spread the gun gives its shots stays. Each kind of shot is turned from its first: v155 waited
// for one aimed right at the game's point first (within a quarter of a degree) - with the DC-17m's spread that was its
// 7th shot, so a burst went off the barrel before it was turned. Now a kind is only left alone once its shots are seen
// aimed down the barrel more often than at the game's point (where the two lines are a degree or more apart, each shot
// counts for the nearer) - and one that's right down the barrel already (within a quarter of a degree, the game's point
// three quarters or more off it) is left as it is whatever its kind (v157). The left pistol's (fired by RCVR down its own
// barrel) aren't touched.
struct AimKind { char cls[48]; int atT, atB; };       // its shots seen nearer the game's target point / the barrel
static AimKind g_aimKinds[16];
static int g_nAimKinds = 0, g_aimLogs = 0, g_offVelocity = -2;
static V3 DirOfRot(const FRotator& r) { const float p = r.Pitch * kRotToRad, y = r.Yaw * kRotToRad; return v3(cosf(p) * cosf(y), cosf(p) * sinf(y), sinf(p)); }
static float AngDeg(V3 a, V3 b) { return acosf(fmaxf(-1.0f, fminf(1.0f, dot(a, b)))) / kDeg; }
static V3 RotateOnto(V3 v, V3 from, V3 to)           // v, turned by the turn that takes from onto to (unit vectors)
{
    V3 k = cross(from, to);
    const float sn = len(k), cs = dot(from, to);
    if (sn < 1e-7f) return v;
    k = mul(k, 1.0f / sn);
    return add(add(mul(v, cs), mul(cross(k, v), sn)), mul(k, dot(k, v) * (1.0f - cs)));   // (Rodrigues)
}
static void ShotDownBarrel(void* proj, const char* cls)
{
    if (!g_cfg.shotsDownBarrel || g_leftFiring || !g_haveEye || g_scriptedNow || g_calib || !Motion_Active() || VR_InScreenMode()) return;
    int offLoc, offRot;
    if (!UE2_ActorOffsets(offLoc, offRot) || IsBadReadPtr((uint8_t*)proj + offLoc, 12) || IsBadReadPtr((uint8_t*)proj + offRot, 12)) return;
    V3 F, R, U;
    if (!GunAxes(F, R, U)) return;                       // the aim RCVR gives the game: down the gun's barrel
    const V3 Fw = norm(ToWorldDir(F));
    FVector T;
    void* pc = g_lastPC;
    if (!pc || !UE2_IsLive(pc) || !UE2_TargetLocation(pc, T)) return;
    const FVector L = *(const FVector*)((uint8_t*)proj + offLoc);
    FRotator* Rr = (FRotator*)((uint8_t*)proj + offRot);
    V3 c = sub(v3(T.X, T.Y, T.Z), v3(L.X, L.Y, L.Z));
    const float dist = len(c);
    if (!(dist > 1.0f)) return;
    c = mul(c, 1.0f / dist);
    const V3 a = DirOfRot(*Rr);
    const float conv = AngDeg(c, Fw), toT = AngDeg(a, c), toB = AngDeg(a, Fw);
    AimKind* k = nullptr;                                // (what's been seen of this kind of shot)
    for (int i = 0; i < g_nAimKinds; ++i) if (!strcmp(g_aimKinds[i].cls, cls)) { k = &g_aimKinds[i]; break; }
    if (!k && g_nAimKinds < 16) { k = &g_aimKinds[g_nAimKinds++]; snprintf(k->cls, sizeof(k->cls), "%s", cls); k->atT = k->atB = 0; }
    const char* what = nullptr;
    V3 nd = a;
    bool turn = false;
    if (conv < 0.15f) what = nullptr;                    // (the game's target point is on the barrel's line: nothing to do)
    else {
        if (k && conv >= 1.0f) { if (toT <= toB) ++k->atT; else ++k->atB; }   // (well apart: which it's nearer says how
        if (toB < 0.25f && conv >= 0.75f)                                       //  this kind is aimed)
            what = "was already right down the barrel - left as it is";         // (v157: a grenade the game throws along your
        else if (k && k->atB >= 2 && k->atB > k->atT)                           //  aim, say - from its first, not its third)
            what = "left as the game aimed it (this kind is aimed down the barrel more often than at the game's target point)";
        else {
            nd = norm(RotateOnto(a, c, Fw)); turn = true;
            what = toT < 0.25f ? "was aimed at the game's target point - now straight down the barrel"
                               : "was aimed at the game's target point, with the gun's spread - turned onto the barrel, its spread kept";
        }
    }
    if (turn) {
        g_turnedProj = proj;                             // (BoltTrack, next: its flight is checked against this a frame on)
        Rr->Yaw   = Norm16(ToRot(atan2f(nd.y, nd.x)));
        Rr->Pitch = Norm16(ToRot(atan2f(nd.z, sqrtf(nd.x * nd.x + nd.y * nd.y))));
        if (g_offVelocity == -2) g_offVelocity = OffIn("Actor", "Velocity");   // (a speed it already has: turned with it)
        if (g_offVelocity > 0 && !IsBadReadPtr((uint8_t*)proj + g_offVelocity, 12)) {
            FVector* v = (FVector*)((uint8_t*)proj + g_offVelocity);
            const float sp = sqrtf(v->X * v->X + v->Y * v->Y + v->Z * v->Z);
            if (sp > 1.0f) { v->X = nd.x * sp; v->Y = nd.y * sp; v->Z = nd.z * sp; }
        }
    }
    if (what && g_aimLogs < 12) {
        ++g_aimLogs;
        Log("Shots: '%s' %s (the game's target point %.0f units away, %.1f deg off the barrel; the shot %.1f deg off that point's line, "
            "%.1f off the barrel; this kind's seen nearer the point %d, the barrel %d)", cls, what, dist, conv, toT, toB, k ? k->atT : 0, k ? k->atB : 0);
    }
}
// A projectile your pawn just fired (ue2.cpp: its PreBeginPlay): where it starts against the muzzle of the gun you see
// (DrawnMuzzle - where RCVR has the shots leave), and which way it flies against that gun's barrel as it's drawn. The
// first three of each gun's, twelve in all. A shot that starts behind the muzzle, or flies off the barrel, shows here.
void Motion_ShotSpawned(void* proj, const char* cls)
{
    if (!proj || !cls) return;
    g_turnedProj = nullptr;
    ShotDownBarrel(proj, cls);                           // (straight down the barrel, not at what your eye's line hits)
    BoltTrack(proj, cls);                                // (a laser bolt: sent off at its full speed, kept hidden until it's
                                                         //  out of the barrel, and drawn leaving the gun you hold as you move)
    if (g_shotLogs >= kShotLogs) return;
    static char seen[8][64]; static int seenN[8]; static int nSeen = 0;
    int k = -1;
    for (int i = 0; i < nSeen; ++i) if (!strcmp(seen[i], cls)) { k = i; break; }
    if (k < 0) { if (nSeen >= 8) return; k = nSeen++; snprintf(seen[k], sizeof(seen[k]), "%s", cls); seenN[k] = 0; }
    if (seenN[k] >= 3) return;
    int offLoc, offRot;
    if (!g_haveEye || !UE2_ActorOffsets(offLoc, offRot) || IsBadReadPtr((uint8_t*)proj + offLoc, 12) ||
        IsBadReadPtr((uint8_t*)proj + offRot, 12)) return;
    WeaponCfg* w = DrawnCfg();
    const int hand = g_leftFiring ? 0 : 1;
    V3 gF, gR, gU, gO, muzzle;
    if (!w || !GunWorldHand(w, hand, gF, gR, gU, gO)) return;
    const bool onModel = DrawnMuzzle(hand, muzzle);
    if (!onModel) muzzle = add(ToWorldPos(g_hand[hand].grip.pos), mul(gF, MuzzleFwd()));
    const FVector L = *(const FVector*)((uint8_t*)proj + offLoc);
    const FRotator Rr = *(const FRotator*)((uint8_t*)proj + offRot);
    const V3 d = sub(v3(L.X, L.Y, L.Z), muzzle);
    const float p = Rr.Pitch * kRotToRad, y = Rr.Yaw * kRotToRad;
    const V3 dir = v3(cosf(p) * cosf(y), cosf(p) * sinf(y), sinf(p));
    const float off = acosf(fmaxf(-1.0f, fminf(1.0f, dot(dir, gF)))) / kDeg, along = dot(d, gF);
    ++seenN[k]; ++g_shotLogs;
    Log("Shots: %s'%s' started %.1f units %s the muzzle of the gun you see (%+.1f right, %+.1f up of its barrel line) and "
        "flies %.1f deg off its barrel%s", hand == 0 ? "the left pistol's " : "", cls, fabsf(along), along >= 0.0f ? "in front of" : "behind",
        dot(d, gR), dot(d, gU), off, onModel ? "" : " (no model to find its muzzle on: MuzzleForward in front of your hand)");
    static bool looked[8];                               // (each gun's once - one looked at at a time)
    if (!looked[k] && !g_shotFx.proj) { looked[k] = true; ShotLook(proj, cls, v3(L.X, L.Y, L.Z), dir); }
}
static bool LeftHandleVec(WeaponCfg* w, V3& hv)
{
    if (!w || !w->socket || w->sockLGrip <= 0 || g_cfg.leftHanded || !w->haveBox || ExactGrip(w) < 0) return false;
    float k = w->scale * g_gameDS, ws = g_cfg.worldScale;
    if (!(k > 0.0f) || !(ws > 0.0f)) return false;
    float hA = 0, hU = 0; GunHandle(w, hA, hU);
    // your grip point in the gun's frame (as GunWorldHand places the gun), then the handle's
    float ax = w->gx + hA * k, ay = w->gy, az = w->gz + hU * k;
    V3 g = v3((k * w->sockL[0] - ax) / ws, (k * w->sockL[1] - ay) / ws, (k * w->sockL[2] - az) / ws);
    if ((void*)w == g_sgPumpCfg) g.x -= g_sgPumpM;          // the shotgun's handle goes back with its pump slide
    // ...along the gun's axes, which are the hand's turned by the gun's trims: back into the hand's axes
    V3 Ft = v3(1, 0, 0), Rt = v3(0, 1, 0), Ut = v3(0, 0, 1);
    TrimAxes(w, 1.0f, Ft, Rt, Ut);
    hv = add(add(mul(Ft, g.x), mul(Rt, g.y)), mul(Ut, g.z));
    return len(hv) > 0.02f;
}
// 1: the point is under the gun, as a hand holding it from below; 0: it isn't (above: cm over the underside,
// side: cm off its centre line); -2: past the muzzle / behind the stock; -1: can't tell.
static int UnderGunTest(WeaponCfg* w, V3 tpos, float* above, float* side, float reach)
{
    V3 Fw, Rw, Uw, O;
    if (!w || !w->haveBox || w->mf < 0 || w->mu < 0 || !GunWorld(w, Fw, Rw, Uw, O)) return -1;
    float k = w->scale * g_gameDS;
    if (!(k > 0.0f)) return -1;
    V3 rel = sub(ToWorldPos(tpos), O);
    float a = dot(rel, Fw) / k, u = dot(rel, Uw) / k, r = dot(rel, Rw) / k;      // mesh units: along, up, right
    if (a > Reach(w, w->mf) || a < -Reach(w, w->mf ^ 1)) return -2;              // in front of the muzzle / behind the stock
    float bottom, centre;
    if (!GunUnderside(w, a, bottom, centre)) return -1;
    float cm = 0.01f * g_cfg.worldScale / k;                                       // a centimetre in mesh units
    if (above) *above = (u - bottom) / cm;
    if (side) *side = fabsf(r - centre) / cm;
    // your controller's grip point sits in your fist: a few cm below the palm on the underside, or a little
    // up the gun's flank when your fingers wrap round it
    const float k2 = reach > 0.1f ? reach : 1.0f;            // (Two-handed reach: the zone that many times as big)
    return (u < bottom + 3.0f * cm * k2 && u > bottom - 14.0f * cm * k2 && fabsf(r - centre) < 7.0f * cm * k2) ? 1 : 0;
}
static bool UnderGun(WeaponCfg* w, V3 tpos, float reach)
{
    float ab = 0.0f, sd = 0.0f;
    int t = UnderGunTest(w, tpos, &ab, &sd, reach);
    static DWORD logged = 0;
    if (t == 0 && GetTickCount() - logged > 2000) {
        logged = GetTickCount();
        Log("Two-handed: the DC-17m is held from below - your hand was %.0f cm %s its underside, %.0f cm to the side",
            fabsf(ab), ab > 0.0f ? "above" : "below", sd);
    }
    return t == 1 || t == -1;                                                      // (can't tell: as before)
}

// The size of the guns held in the commando's own grip (world units per model unit): the game's own proportions, gun
// and commando hand to the same scale - your hand its real size, or with the full body's own hands (BodyHands 1)
// theirs, as the game draws the commando's gun on him. Eased over a moment as the body's hands come and go. The guns
// in your hand, on your body (holsters) and the DC-17m's modules and the grenades all go by it.
static float ExactGunK()
{
    float real = g_cfg.worldScale * g_cfg.handScale * Hands_UnitMetres();
    float want = UE2_BodyGunScale();
    if (!(want > 0.0f)) want = real;
    static float cur = 0.0f; static double lastT = 0.0; static bool logged = false;
    double now = NowSec();
    if (!(cur > 0.0f) || now - lastT > 1.0 || now < lastT) cur = want;
    else { float a = (float)(now - lastT) * 8.0f; cur += (want - cur) * (a > 1.0f ? 1.0f : a); }
    lastT = now;
    if (want != real && !logged) { logged = true; Log("Full body's own hands: the guns drawn at their size (%.2f, against your hand's %.2f)", want, real); }
    return cur;
}
// How much bigger than its glove a hand is drawn (the full body's own hand: BodyHands), 1 = the glove. hand: g_hand's.
static float HandDrawScale(int hand)
{
    bool left = (hand == 0) != g_cfg.leftHanded;
    float bs = UE2_BodyHandSize(left ? 0 : 1), gs = g_cfg.worldScale * g_cfg.handScale * Hands_UnitMetres();
    return (bs > 0.0f && gs > 0.0f) ? bs / gs : 1.0f;
}
// Size multiplier for the held third-person model. Unless you sized it yourself, it is set so the gun
// has a real-world length: about 0.30 m for a sidearm, 0.65 m for a rifle.
float Motion_WeaponScale(float gameDS)
{
    if (!g_weaponName[0] || strncmp(g_weaponName, "3P.", 3) != 0) return 1.0f;
    WeaponCfg* w = GetWeaponCfg(g_weaponName);
    if (gameDS > 0.001f) g_gameDS = gameDS;
    if (w->haveBox && !w->userSized && w->mf >= 0 && ExactGrip(w) >= 0) {
        // the game's own proportions: gun and commando hand at the same scale (ExactGunK)
        float k = ExactGunK();                                                  // world units per model unit
        w->base = k / g_gameDS;
        if (!w->sizeLogged) {
            w->sizeLogged = true;
            float lenM = (w->bmax[w->mf / 2] - w->bmin[w->mf / 2]) * k / g_cfg.worldScale;
            Log("3P weapon '%s': sized to the game's first-person proportions (%.2f m long, size %.2f) - the commando grip fits it exactly%s",
                w->name, lenM * GunMul(w), w->base * GunMul(w) * (w->socket ? w->sockS : 1.0f),
                GunMul(w) != 1.0f ? " (with Gun size)" : "");
        }
    } else if (w->haveBox && !w->userSized && w->mf >= 0) {
        float lenUU = (w->bmax[w->mf / 2] - w->bmin[w->mf / 2]) * g_gameDS;       // as the game draws it
        float target = (lenUU < 40.0f ? 0.30f : 0.65f) * g_cfg.worldScale;
        if (lenUU > 1.0f) w->base = target / lenUU;
        if (!w->sizeLogged) {
            w->sizeLogged = true;
            Log("3P weapon '%s': %.0f units long as the game draws it -> size %.2f for a %.2f m %s",
                w->name, lenUU, w->base, target / g_cfg.worldScale, lenUU < 40.0f ? "sidearm" : "rifle");
        }
    }
    w->scale = w->base * GunMul(w);                     // (yours or the game's - with Gun size on top)
    {   // Gun size, as it changes (the menu)
        static float lastMul = 1.0f; static int logs = 0;
        if (GunMul(w) != lastMul && logs++ < 6) {
            lastMul = GunMul(w);
            Log("Gun size: every gun %.2f times its own size (now '%s' %.2f)", lastMul, w->name, w->scale);
        }
    }
    return w->scale * (w->socket ? w->sockS : 1.0f);   // socket guns: the model itself is drawn at the fit's scale
}

// The third-person model as the game holds it on the (hidden) body, which aims where the gun
// does: work out which of the mesh's axes is the barrel and which is the top, once per model.
void Motion_NoteGamePose(const FRotator& r)
{
    if (!g_weaponName[0]) return;
    WeaponCfg* w = GetWeaponCfg(g_weaponName);
    if (!w->autoAxes || g_gunHeldMs < 600) return;          // let the weapon-switch animation finish
    static int tries = 0; static char lastName[64] = "";
    if (strcmp(lastName, w->name) != 0) { snprintf(lastName, sizeof(lastName), "%s", w->name); tries = 0; }
    if (tries > 200) return;
    ++tries;
    V3 F, R, U; if (!GunAxes(F, R, U)) return;
    V3 fw = ToWorldDir(F); fw.z = 0; fw = norm(fw);
    float p = r.Pitch * kRotToRad, y = r.Yaw * kRotToRad, rl = r.Roll * kRotToRad;
    float cp = cosf(p), sp = sinf(p), cy = cosf(y), sy = sinf(y), cr = cosf(rl), sr = sinf(rl);
    V3 X = v3(cp * cy, cp * sy, sp);
    V3 Y = v3(sr * sp * cy - cr * sy, sr * sp * sy + cr * cy, -sr * cp);
    V3 Z = v3(-(cr * sp * cy + sr * sy), cy * sr - cr * sp * sy, cr * cp);
    V3 up = v3(0, 0, 1);
    float cf, cu;
    int mf = SnapAxis(v3(dot(fw, X), dot(fw, Y), dot(fw, Z)), -1, cf);
    int mu = SnapAxis(v3(dot(up, X), dot(up, Y), dot(up, Z)), mf, cu);
    if (cf < 0.75f || cu < 0.6f) {
        if (tries == 200) Log("3P weapon '%s': could not work out its orientation automatically - use F12 (90 deg clicks)", w->name);
        return;
    }
    w->mf = mf; w->mu = mu; w->autoAxes = false;
    static const char* nm[6] = { "+X", "-X", "+Y", "-Y", "+Z", "-Z" };
    Log("3P weapon '%s': barrel is mesh %s, top is mesh %s (confidence %.2f / %.2f) - press F12 twice to save it", w->name, nm[mf], nm[mu], cf, cu);
}

static void* g_heldTPDef = nullptr;                 // the held gun's third-person model's class defaults (its skins)
// Called from the UCanvas::DrawActor hook with the game's first-person weapon. Chooses what to
// draw instead (the weapon's third-person model, which has no arms) and where.
// During scripted scenes (briefing / rappel, cutscenes, being down) the game still draws its flat-screen
// first-person arms + gun in front of the camera; in VR they just float there. Hide them - your hands stay.
bool Motion_HideOverlayActor(void* actor)
{
    if (!actor || actor == g_hudActor || !g_scriptedNow || !Motion_Active() || VR_InScreenMode()) return false;
    static int logged = 0;
    if (!logged++) Log("Scripted scene: hiding the game's first-person arms and gun (your VR hands stay)");
    return true;
}

// The game's first-person arms doing an action - the hand signal "weapon" (CTInventory.HandSignal): squad orders, hacking
// a panel, a door charge, a demolition charge or its plunger, a mine, a bacta dispenser. In VR they float in front of you
// (they're the flat screen's arms, drawn at its camera), so unless you've asked for them (Action animations) they're not
// drawn: your own hands and body stay, and the action happens all the same.
bool Motion_HideActionArms(void* actor, const char* cls)
{
    if (g_cfg.actionAnims || !actor || actor == g_hudActor || !cls || !strstr(cls, "HandSignal") ||
        !Motion_Active() || VR_InScreenMode()) return false;
    static int logged = 0;
    if (!logged++) Log("Action animations off: the game's first-person arms doing an action (squad order, panel, charge, bacta) "
                       "aren't drawn - your own hands stay (VR menu: Action animations)");
    return true;
}

bool Motion_WeaponDraw(void* fpWeapon, const char* cls, void** drawActor, FVector& loc, FRotator& rot, float& fov)
{
    if (!fpWeapon || fpWeapon == g_hudActor || !Motion_Active() || VR_InScreenMode()) return false;
    // Hand signals (squad commands) are a gesture, not a gun: let the game play its own animation.
    if (cls && strstr(cls, "HandSignal")) return false;
    // Scripted scenes (mission-start rappel from the gunship): leave the weapon to the game too.
    if (g_scriptedNow) return false;

    char name[64]; snprintf(name, sizeof(name), "%s", cls ? cls : "Weapon");
    g_weaponActor = fpWeapon; g_weaponSeenMs = GetTickCount();

    // Third-person model (Inventory.ThirdPersonActor) when hands are on.
    void* tp = nullptr;
    static int offTP = -2;
    if (g_cfg.hands && g_cfg.thirdPersonWeapon) {
        if (offTP == -2) offTP = UE2_PropOffset("ThirdPersonActor");
        if (offTP >= 0) {
            void* a = *(void**)((uint8_t*)fpWeapon + offTP);
            char acls[96] = "";
            if (a && !IsBadReadPtr(a, 0x200) && UE2_ClassName(a, acls, sizeof(acls))) tp = a;
        }
        // Not set on this weapon: look for a "...Attachment" actor attached to the player's body.
        static int offInst = -2, offAtt = -1;
        if (!tp) {
            if (offInst == -2) {
                offInst = UE2_PropOffsetOf(fpWeapon, "Instigator");
                if (offInst < 0x30) offInst = -1;           // 0 = a function parameter of the same name, not the property
            }
            // your body: the camera's view actor (PlayerCalcView), or the weapon's Instigator
            void* pawn = g_viewActor;
            if (!pawn && offInst >= 0) pawn = *(void**)((uint8_t*)fpWeapon + offInst);
            if (pawn && IsBadReadPtr(pawn, 0x800)) pawn = nullptr;
            // Actor.Attached is a TArray<Actor*> {data, num, max}: find it by its contents once
            static DWORD nextScan = 0;
            auto findIn = [&](int off) -> void* {
                void** data = *(void***)((uint8_t*)pawn + off);
                int num = *(int*)((uint8_t*)pawn + off + 4), mx = *(int*)((uint8_t*)pawn + off + 8);
                if (!data || num <= 0 || num > 32 || mx < num || mx > 256 || IsBadReadPtr(data, num * 4)) return nullptr;
                for (int i = 0; i < num; ++i) {
                    char acls[96] = "";
                    if (data[i] && !IsBadReadPtr(data[i], 0x200) && UE2_ClassName(data[i], acls, sizeof(acls)) && strstr(acls, "Attachment"))
                        return data[i];
                }
                return nullptr;
            };
            if (pawn && offAtt >= 0) tp = findIn(offAtt);
            if (pawn && !tp && offAtt < 0 && GetTickCount() >= nextScan) {
                nextScan = GetTickCount() + 1000;
                for (int off = 0x30; off < 0x7F0 && !tp; off += 4)
                    if ((tp = findIn(off)) != nullptr) { offAtt = off; Log("Found your body's attached-actors list at +0x%X", off); }
            }
            // Still none (the weapon you start a level with never gets one): ask the weapon to
            // attach its third-person model to your body, as it does when you switch weapons.
            static DWORD firstSeen = 0;
            if (g_attachAsked != fpWeapon) {
                if (!firstSeen) firstSeen = GetTickCount();
                if (pawn && GetTickCount() - firstSeen > 250) {
                    g_attachAsked = fpWeapon; firstSeen = 0;
                    g_attachWeapon = fpWeapon; g_attachPawn = pawn;     // done on the next game tick
                }
            }
        }
    }
    g_tpActor = tp;
    char key[96];
    static DWORD keySince = 0;
    if (tp) { char acls[80] = ""; UE2_ClassName(tp, acls, sizeof(acls)); snprintf(key, sizeof(key), "3P.%s", acls); }
    else snprintf(key, sizeof(key), "%s", name);
    if (strcmp(key, g_weaponName) != 0) {
        snprintf(g_weaponName, sizeof(g_weaponName), "%s", key);
        keySince = GetTickCount();
        Log("Holding weapon '%s'%s", name, tp ? " - drawing its third-person model in your hand"
            : (g_cfg.hands && g_cfg.thirdPersonWeapon ? " - no third-person model found, using the first-person arms + gun" : ""));
    }
    WeaponCfg* w = GetWeaponCfg(key);
    if (tp && !w->bboxTried) { w->bboxTried = true; BBoxAxes(tp, w); }
    {   // its class's defaults (their skins: pieces of it drawn apart, the SMG's latch, look as it does)
        static void* lastTP = nullptr; static unsigned lastGen = 0;
        if (tp != lastTP || lastGen != UE2_ObjectsGen()) {
            lastTP = tp; lastGen = UE2_ObjectsGen();
            void* cls = (tp && !IsBadReadPtr((uint8_t*)tp + 0x24, 4)) ? *(void**)((uint8_t*)tp + 0x24) : nullptr;
            g_heldTPDef = cls ? UE2_DefaultObject(cls) : nullptr;
        }
    }

    V3 Fw, Rw, Uw, origin;
    if (!GunWorld(w, Fw, Rw, Uw, origin)) return false;
    loc.X = origin.x; loc.Y = origin.y; loc.Z = origin.z;
    g_gunHeldMs = GetTickCount() - keySince;
    if (tp && w->mf >= 0 && w->mu >= 0) {
        // mesh barrel axis b -> Fw, mesh top axis u -> Uw: actor axes X = M e_x, Z = M e_z
        V3 b = AxisVec(w->mf), u = AxisVec(w->mu), c = cross(b, u), FxU = cross(Fw, Uw);
        V3 X = add(add(mul(Fw, b.x), mul(Uw, u.x)), mul(FxU, c.x));
        V3 Z = add(add(mul(Fw, b.z), mul(Uw, u.z)), mul(FxU, c.z));
        rot = RotFromAxes(X, Z);
    } else rot = RotFromAxes(Fw, Uw);
    if (tp) SocketShift(w, w->scale * g_gameDS, loc, rot);
    {   // holsters: not in your hand - in its holster on your body (or still flying back to it)
        V3 P, F, R, U; int sl = CurSlot();
        if (tp && sl >= 0 && w->mf >= 0 && w->mu >= 0 && Holster_On() && !Holster_GunOut() && HolsterPose(sl, fpWeapon, 1, P, F, R, U))
            AnchorPose(w, w->scale * g_gameDS, P, F, R, U, loc, rot);
    }
    *drawActor = tp ? tp : fpWeapon;
    float gf = VR_GameFov();
    if (gf > 1.0f) fov = gf;            // real camera FOV = true size
    return true;
}

// ---- hands: world-space frames and finger curls for the glove renderer
static float Smooth(float& state, float target, float k) { state += (target - state) * k; return state; }

static void GetHandsNow(HandFrame out[2], bool force);
// The prologue's briefing "weapons" (CTInventory.Baby, Boy, BriefingHelmet: the baby's arms in the growth tank, the boy's
// training helmet in the classroom, the commando's arms putting his helmet on). The game shows one in front of your eyes
// while it briefs you (ACTION_Briefing: its Briefing state, the weapon given). ue2.cpp draws it moved with your head; while
// it's shown, your own gloves and body aren't drawn (you're a baby, a boy, or your hands are full of helmet). In any of its
// states: the helmet goes onto your head as the BriefingHelmet's put-down (its DownWeapon state, the whole ten seconds of
// the armoury scene) - left out for being put away, that scene had you standing there with empty hands.
static bool BriefingArmsClass(const char* c) { return c && (!strcmp(c, "Baby") || !strcmp(c, "Boy") || !strcmp(c, "BriefingHelmet")); }
bool Motion_InBriefing() { return g_ctrlState[0] && strstr(g_ctrlState, "Briefing") != nullptr; }
// Each of them belongs to one scene - the baby's arms to the growth tanks, the boy's helmet to the classroom, the helmet in
// your hands to the armoury - and stays in your inventory after it. On the way into the battle simulator the game brings
// the baby's arms back for a moment, until the simulator's own gun is given (the level calls it the "baby hands bug"),
// behind a black-out its frame effects draw. So one whose scene is over - another shown since, or the game has moved you
// on (Briefing_SceneOver) - isn't shown again. (The state - g_briefCur, g_briefDone - is with the teleport code above;
// each level starts afresh.)
static void BriefingFresh()
{
    if (g_briefGen == g_levelGen) return;
    g_briefGen = g_levelGen; g_briefCur[0] = 0; g_briefNDone = 0;
}
static void BriefingRetire(const char* cn)
{
    if (!cn[0]) return;
    for (int i = 0; i < g_briefNDone; ++i) if (!strcmp(g_briefDone[i], cn)) return;
    if (g_briefNDone < 4) snprintf(g_briefDone[g_briefNDone++], sizeof(g_briefDone[0]), "%s", cn);
}
// The game moved you on: the one shown as of the tick before (cls) - not one the next scene may have shown since.
static void Briefing_SceneOver(const char* cls)
{
    BriefingFresh();
    if (!cls || !cls[0]) return;
    Log("Briefing: scene over - the game's '%s' won't be shown again", cls);
    BriefingRetire(cls);
    if (!strcmp(g_briefCur, cls)) g_briefCur[0] = 0;
}
bool Motion_BriefingArmsShown()
{
    static DWORD lastMs = 0; static bool last = false;
    DWORD now = GetTickCount();
    if (now - lastMs < 40) return last;
    lastMs = now; last = false;
    if (!Motion_InBriefing()) return false;
    void* w = PawnWeapon();
    char cn[64] = "";
    if (!w || !UE2_IsLive(w) || !UE2_ClassName(w, cn, sizeof(cn)) || !BriefingArmsClass(cn)) return false;
    BriefingFresh();
    if (strcmp(g_briefCur, cn)) {
        bool done = false;
        for (int i = 0; i < g_briefNDone; ++i) if (!strcmp(g_briefDone[i], cn)) { done = true; break; }
        if (done) {
            static char said[24] = "";
            if (strcmp(said, cn)) { snprintf(said, sizeof(said), "%s", cn); Log("Briefing: the game's '%s' back after its scene - not shown", cn); }
            return false;
        }
        BriefingRetire(g_briefCur);                  // (another one now: that one's scene is over)
        snprintf(g_briefCur, sizeof(g_briefCur), "%s", cn);
    }
    last = true;                                     // (any state: the helmet goes on as the BriefingHelmet's put-down)
    static char said[64] = "";
    if (last && strcmp(said, cn)) {
        snprintf(said, sizeof(said), "%s", cn);
        Log("Briefing: the game's '%s' in front of your eyes - your own gloves and body hidden while it is", cn);
    }
    return last;
}
// Once per rendered frame (the full body and the glove renderer both ask, for each eye): the same frames each time,
// and the fingers' smoothing steps once a frame.
void Motion_GetHands(HandFrame out[2], bool force)
{
    static uint64_t frame = ~0ull; static bool forced = false; static HandFrame cache[2];
    uint64_t f = VR_FrameIndex();
    if (f != frame || force != forced) { GetHandsNow(cache, force); frame = f; forced = force; }
    out[0] = cache[0]; out[1] = cache[1];
}
static void GetHandsNow(HandFrame out[2], bool force)
{
    out[0].valid = out[1].valid = false;
    if (!force && !g_cfg.hands) return;               // (the full body keeps the gloves: its forearms go into them)
    if (!Motion_Active() || VR_InScreenMode()) return;
    if (Motion_BriefingArmsShown()) return;            // (the prologue: the game's own arms or helmet in front of your eyes)
    if (Turret_FPView()) return;                       // (a turret in its own first-person view: the game's arms are on it)
    static float curls[2][3];
    bool weaponFresh = g_weaponActor && GetTickCount() - g_weaponSeenMs < 300;

    V3 gF, gR, gU, gOrigin; bool haveGun = false;
    if (weaponFresh && Holster_GunOut()) { WeaponCfg* w = GetWeaponCfg(g_weaponName); haveGun = GunWorld(w, gF, gR, gU, gOrigin); }
    V3 lF, lR, lU, lOrigin; bool haveGunL = false;          // dual pistols: the left one
    if (weaponFresh && DualActive()) {
        WeaponCfg* w = GetWeaponCfg(g_weaponName);
        haveGunL = ExactGrip(w) == 1 && GunWorldHand(w, 0, lF, lR, lU, lOrigin);
    }
    if (Turret_Active()) haveGun = haveGunL = false;         // (on a turret: no gun in your hands, only the turret's)

    for (int i = 0; i < 2; ++i) {
        Hand& h = g_hand[i];
        HandFrame& f = out[i];
        if (!h.grip.valid || !h.aim.valid) continue;
        bool left = (i == 0) != g_cfg.leftHanded;     // physical left hand?
        f.left = left;
        // Hand frame from the controller's aim pose: X = fingers forward, Z = back of hand (outward), Y completes.
        V3 F = ToWorldDir(h.aim.F), R = ToWorldDir(h.aim.R), U = ToWorldDir(h.aim.U);
        // optional trims (degrees), mirrored for the left hand
        float sgn = left ? -1.0f : 1.0f;
        if (g_cfg.handPitch) { F = RotAxis(F, R, g_cfg.handPitch * kDeg); U = RotAxis(U, R, g_cfg.handPitch * kDeg); }
        if (g_cfg.handYaw)   { F = RotAxis(F, U, sgn * g_cfg.handYaw * kDeg); R = RotAxis(R, U, sgn * g_cfg.handYaw * kDeg); }
        if (g_cfg.handRoll)  { R = RotAxis(R, F, sgn * g_cfg.handRoll * kDeg); U = RotAxis(U, F, sgn * g_cfg.handRoll * kDeg); }
        V3 X = F, Z = left ? mul(R, -1.0f) : R, Y = left ? U : mul(U, -1.0f);
        V3 p = ToWorldPos(h.grip.pos);
        p = add(p, mul(add(add(mul(F, g_cfg.handOffsetFwd), mul(Z, g_cfg.handOffsetOut)), mul(U, g_cfg.handOffsetUp)), g_cfg.worldScale));
        bool onTurret = Turret_GlovePose(i, p, X, Y, Z);   // holding a turret's gun: the glove stays where it took hold

        // finger targets from the Touch sensors
        const vr::VRControllerState_t& st = h.st;
        float trig = st.rAxis[1].x, grip = st.rAxis[2].x;
        bool trigTouch  = (st.ulButtonTouched & vr::ButtonMaskFromId(vr::k_EButton_SteamVR_Trigger)) != 0;
        bool thumbTouch = (st.ulButtonTouched & (vr::ButtonMaskFromId(vr::k_EButton_A) | vr::ButtonMaskFromId(vr::k_EButton_ApplicationMenu) |
                                                 vr::ButtonMaskFromId(vr::k_EButton_SteamVR_Touchpad))) != 0;
        float tIndex = trigTouch ? 0.30f + 0.70f * trig : 0.85f * trig;
        float tGrip  = grip;
        float tThumb = thumbTouch ? 0.75f : 0.15f;

        if ((i == 1 && (haveGun || Revive_Holding())) || (i == 0 && haveGunL)) {   // gun hand: wrapped round the handle, finger on the trigger
            tGrip = 0.9f; tThumb = 0.8f; tIndex = 0.35f + 0.6f * trig;
        }
        if (i == 0 && BlHandle_Busy()) { tGrip = 0.85f; tIndex = 0.78f; tThumb = 0.75f; }   // racking DC-17m charging handle
        if (i == 0 && Sign_PointActive()) { tGrip = 1.0f; tIndex = 0.0f; tThumb = 0.65f; }  // pointing at a squad command marker
        if (onTurret) { tGrip = 0.92f; tThumb = 0.8f; tIndex = 0.3f + 0.65f * trig; }   // round the turret's handle
        if (i == 0 && Reload_HoldsCell()) {
            if (Reload_HoldsRound()) { tGrip = 0.45f; tIndex = 0.52f; tThumb = 0.8f; }       // a round pinched at the fingertips
            else if (const float* c = Reload_HoldCurl()) { tThumb = c[0]; tIndex = c[1]; tGrip = c[2]; }   // a magazine on the palm
            else { tGrip = 0.62f; tIndex = 0.58f; tThumb = 0.7f; }                          // fingers round a power cell
        }
        if (i == 0 && (Module_InHand() || Module_Pulling() || Module_Gripping())) { tGrip = 0.85f; tIndex = 0.80f; tThumb = 0.7f; }   // round a module
        if (Grenade_InHand(i)) { tGrip = 0.62f; tThumb = 0.68f; tIndex = 0.45f + 0.35f * trig; }          // round a grenade
        if (Scav_Holding(i)) { tGrip = 0.72f; tIndex = 0.66f; tThumb = 0.62f; }                           // round a droid
        WeaponCfg* hgw = (i == 0 && haveGun && g_twoHanded && g_twoHandle) ? GetWeaponCfg(g_weaponName) : nullptr;
        V3 hvL;
        bool onHandle = hgw && LeftHandleVec(hgw, hvL);
        V3 hOrigin = gOrigin;                         // (the shotgun's handle: where its pump slide has it)
        if (onHandle && (void*)hgw == g_sgPumpCfg && g_sgPumpW > 0.0f) hOrigin = sub(gOrigin, mul(gF, g_sgPumpW));
        if (onHandle) {
            // on the gun's own handle: the game's left hand there (drawn in the gun's frame below); for the plain
            // glove, its palm at the middle of the handle
            float k = hgw->scale * g_gameDS;
            p = add(hOrigin, add(add(mul(gF, hgw->sockL[0] * k), mul(gR, hgw->sockL[1] * k)), mul(gU, hgw->sockL[2] * k)));
            tGrip = 0.9f; tIndex = 0.85f; tThumb = 0.7f;
        }
        if (i == 0 && haveGun && g_twoHanded && !g_twoHandle && !Module_Pulling()) {
            // support hand locked to the gun where it grabbed: under the barrel, palm up,
            // fingers wrapping round to the far side - it moves with the gun, not with the controller
            float ws = g_cfg.worldScale;
            V3 grip = ToWorldPos(g_hand[1].grip.pos);
            float along = g_grabAlong, up = 0.0f;
            WeaponCfg* gw = GetWeaponCfg(g_weaponName);
            float side = 0.0f;
            V3 base = grip;                                   // what along/up/side are measured from
            if (gw->haveBox && gw->mf >= 0 && gw->mu >= 0) {
                float eff = gw->scale * g_gameDS / ws;        // mesh units -> metres
                float hA = 0, hU = 0; GunHandle(gw, hA, hU);
                float front = (Reach(gw, gw->mf) - hA) * eff; // muzzle distance in front of the hand
                if (along > front - 0.04f) along = front - 0.04f;
                if (along < 0.08f) along = 0.08f;
                float aM = along / eff + hA;                  // mesh units from the model origin
                float bottom, centre;
                base = gOrigin;                               // mesh-relative from here on
                if (eff > 0 && GunUnderside(gw, aM, bottom, centre)) {
                    up = bottom * eff - 0.016f * HandDrawScale(0);   // palm (1.4 cm thick, at the hand's size) against the underside
                    side = centre * eff;                      // under the middle of the gun at that point
                } else {
                    up = -(Reach(gw, gw->mu ^ 1) * eff + 0.016f * HandDrawScale(0));
                }
                along = aM * eff;
            }
            p = add(base, add(add(mul(gF, along * ws), mul(gU, (up + g_cfg.supportUp) * ws)), mul(gR, (side + g_cfg.supportSide) * ws)));
            // the normal left-hand frame (fingers forward, back of hand left, index up) rolled a
            // quarter turn: palm up under the handguard, fingers along the gun, curling up its sides
            // fingers along the gun but angled up and across a little, so the wrist and forearm
            // drop away below-left of the gun instead of sticking up into view
            float hs = left ? 1.0f : -1.0f;
            V3 sX = norm(add(add(gF, mul(gU, 0.55f)), mul(gR, 0.35f * hs)));
            V3 sY = mul(gR, -1.0f);            // (with the left glove mirrored, this is the index side for either hand)
            sY = norm(sub(sY, mul(sX, dot(sY, sX))));
            V3 sZ = v3(sX.y * sY.z - sX.z * sY.y, sX.z * sY.x - sX.x * sY.z, sX.x * sY.y - sX.y * sY.x);   // = X x Y (back of hand, down)
            X = sX; Y = sY; Z = sZ;
            tGrip = 0.8f; tIndex = 0.75f; tThumb = 0.55f;
        }
        {   // physical melee: the striking hand balls into a fist and the wrist knife comes out
            float fist = MeleeFist(i);
            if (fist > 0) { tIndex += (1 - tIndex) * fist; tGrip += (1 - tGrip) * fist; tThumb += (0.85f - tThumb) * fist; }
            f.knife = KnifeOut(i);
            if (fist > 0.5f) { curls[i][0] = tIndex; curls[i][1] = tGrip; curls[i][2] = tThumb; }   // snap, no lag
        }
        f.curlIndex = Smooth(curls[i][0], tIndex, 0.35f);
        f.curlGrip  = Smooth(curls[i][1], tGrip,  0.35f);
        f.curlThumb = Smooth(curls[i][2], tThumb, 0.35f);
        f.pos[0] = p.x; f.pos[1] = p.y; f.pos[2] = p.z;
        f.X[0] = X.x; f.X[1] = X.y; f.X[2] = X.z;
        f.Y[0] = Y.x; f.Y[1] = Y.y; f.Y[2] = Y.z;
        f.Z[0] = Z.x; f.Z[1] = Z.y; f.Z[2] = Z.z;
        f.scale = g_cfg.worldScale * g_cfg.handScale;
        f.gun = false; f.gunScale = 0.0f; f.gunMirror = false; f.gunSupport = false;
        if (onHandle) {                                 // the game's own left hand on that handle, in the gun's frame
            f.gun = true; f.gunKind = hgw->sockLGrip; f.gunMirror = false; f.gunSupport = true;
            f.gunScale = hgw->scale * g_gameDS;
            f.gunPalm[0] = hOrigin.x; f.gunPalm[1] = hOrigin.y; f.gunPalm[2] = hOrigin.z;
            f.gunF[0] = gF.x; f.gunF[1] = gF.y; f.gunF[2] = gF.z;
            f.gunR[0] = gR.x; f.gunR[1] = gR.y; f.gunR[2] = gR.z;
            f.gunU[0] = gU.x; f.gunU[1] = gU.y; f.gunU[2] = gU.z;
            static char loggedFor[64] = "";
            if (strcmp(loggedFor, hgw->name) != 0) { snprintf(loggedFor, sizeof(loggedFor), "%s", hgw->name); Log("Support hand: on '%s''s own handle, as the game holds it", hgw->name); }
        }
        if (i == 0 && haveGunL) {                       // the left pistol: the game's pistol grip, mirrored for this hand
            WeaponCfg* gw = GetWeaponCfg(g_weaponName);
            f.gun = true; f.gunKind = 1; f.gunMirror = true;
            f.gunScale = gw->scale * g_gameDS;
            f.gunPalm[0] = lOrigin.x; f.gunPalm[1] = lOrigin.y; f.gunPalm[2] = lOrigin.z;
            f.gunF[0] = lF.x; f.gunF[1] = lF.y; f.gunF[2] = lF.z;
            f.gunR[0] = lR.x; f.gunR[1] = lR.y; f.gunR[2] = lR.z;
            f.gunU[0] = lU.x; f.gunU[1] = lU.y; f.gunU[2] = lU.z;
        }
        if (i == 1 && haveGun) {
            // the gun's handle (where the palm wraps it), so the commando's gripping hand can be fitted to the gun
            WeaponCfg* gw = GetWeaponCfg(g_weaponName);
            float hA = 0, hU = 0; bool hh = GunHandle(gw, hA, hU);
            float k = gw->scale * g_gameDS;                   // mesh units -> world units
            // the bottom of the handle, on its centre line: the game's gun-hand is fitted with its little finger there
            V3 hp = hh ? add(gOrigin, add(mul(gF, hA * k), mul(gU, gw->handleLo * k)))
                       : sub(ToWorldPos(g_hand[1].grip.pos), mul(gU, 0.05f * g_cfg.worldScale));
            f.gunKind = (strstr(g_weaponName, "DC15") || strstr(g_weaponName, "Pistol")) ? 1 : 0;
            f.gunScale = 0.0f;
            int ex = ExactGrip(gw);
            if (ex >= 0 && k > 0.0f) {          // the game's own hold, in the model's frame
                f.gunKind = ex; f.gunScale = k; hp = gOrigin;
                static char loggedFor[64] = "";
                if (strcmp(loggedFor, gw->name) != 0) {
                    snprintf(loggedFor, sizeof(loggedFor), "%s", gw->name);
                    static const char* kGripName[] = { "rifle", "pistol", "SMG", "shotgun", "heavy repeater (top handle)",
                                                       "concussion rifle", "bowcaster", "elite beam (hand inside the gun)" };
                    Log("Gun hand: the game's own %s grip, fitted exactly to '%s'",
                        (ex >= 0 && ex < (int)(sizeof(kGripName) / sizeof(kGripName[0]))) ? kGripName[ex] : "rifle", gw->name);
                }
            }
            f.gun = true;
            f.gunPalm[0] = hp.x; f.gunPalm[1] = hp.y; f.gunPalm[2] = hp.z;
            f.gunF[0] = gF.x; f.gunF[1] = gF.y; f.gunF[2] = gF.z;
            f.gunR[0] = gR.x; f.gunR[1] = gR.y; f.gunR[2] = gR.z;
            f.gunU[0] = gU.x; f.gunU[1] = gU.y; f.gunU[2] = gU.z;
        }
        f.valid = true;
    }
}

// ---- ammo counter on the gun
// The game shows ammo only on the first-person gun: UHelmet::UpdateWeaponAmmo slides digit textures
// (Ammunition.PannerDigit1/10/100, TexPanner2D.OffsetU = (digit + 2) / 11) and a bar (PannerCharge)
// every frame. VR draws the third-person model instead, so RCVR draws the same panels on it, using
// the offsets the game just set. Offsets from this game's engine.dll; checked by class name.
static const int kOffAmmoType = 0x2D8;       // Weapon.AmmoType
static const int kOffAmmoAmount = 0x2D8;     // Ammunition.AmmoAmount
static const int kOffPanner[4] = { 0x35C, 0x358, 0x354, 0x34C };   // PannerDigit100, 10, 1, PannerCharge
static const int kOffPanU = 0x78;            // TexPanner2D.OffsetU
static bool ObjIs(void* obj, const char* sub)
{
    static void* okObj[16]; static const char* okSub[16]; static bool okRes[16]; static int okN = 0; static unsigned gen = 0;
    if (gen != UE2_ObjectsGen()) { gen = UE2_ObjectsGen(); okN = 0; }      // freed objects: their addresses get reused
    for (int i = 0; i < okN; ++i) if (okObj[i] == obj && okSub[i] == sub) return okRes[i];
    char c[96] = "";
    bool r = obj && !IsBadReadPtr(obj, 0x80) && UE2_ClassName(obj, c, sizeof(c)) && strstr(c, sub);
    int slot = okN < 16 ? okN++ : (int)(((uintptr_t)obj >> 4) & 15);
    okObj[slot] = obj; okSub[slot] = sub; okRes[slot] = r;
    return r;
}
static bool CounterGunDrawn(const WeaponCfg* w);   // the gun has its own display, drawn instead (below)
// Fill one counter: the gun's pose, the digits / bar offsets the game set (or the left pistol's own charge).
static void FillDisplay(GunDisp& d, const WeaponCfg* w, V3 F, V3 R, V3 U, V3 O, void* ammo, float barFill)
{
    int n = *(int*)((uint8_t*)ammo + kOffAmmoAmount);
    if (n < 0) n = 0; if (n > 999) n = 999;
    int dig[3] = { n / 100, (n / 10) % 10, n % 10 };
    for (int c = 0; c < 4; ++c) {
        void* pan = *(void**)((uint8_t*)ammo + kOffPanner[c]);
        d.show[c] = true;
        if (pan && ObjIs(pan, "TexPanner")) d.off[c] = *(float*)((uint8_t*)pan + kOffPanU);
        else if (c < 3) d.off[c] = (dig[c] + 2) / 11.0f;          // the game's encoding
        else d.show[c] = false;                                     // no bar for this ammo
    }
    if (barFill >= 0.0f) { d.show[3] = true; d.off[3] = -0.5f * (1.0f - barFill); }
    d.kind = 4;
    if (w->mf == 0 && w->mu == 4) {                  // models built in the first-person gun's frame
        if (strstr(w->name, "DC17mBlaster")) d.kind = 0;
        else if (strstr(w->name, "DC17mSniper")) d.kind = 1;
        else if (strstr(w->name, "DC17mAntiArmor")) d.kind = 2;
        else if (strcmp(w->name, "3P.DC15Attachment") == 0) d.kind = 3;
    }
    float k = w->scale * g_gameDS;
    d.k = k;
    d.o[0] = O.x; d.o[1] = O.y; d.o[2] = O.z;
    d.F[0] = F.x; d.F[1] = F.y; d.F[2] = F.z;
    d.R[0] = R.x; d.R[1] = R.y; d.R[2] = R.z;
    d.U[0] = U.x; d.U[1] = U.y; d.U[2] = U.z;
    if (d.kind == 4) {
        // other guns: a small panel on top, above the handle, tilted up toward your eyes
        float hA = 0, hU = 0; GunHandle(const_cast<WeaponCfg*>(w), hA, hU);
        float ws = g_cfg.worldScale;
        float top = UE2_HeldGunTop();                // the animated first-person model is lower than the third-person one
        if (top <= 0.0f) top = Reach(w, w->mu);
        V3 c = add(O, add(mul(F, hA * k), mul(U, top * k + 0.004f * ws)));
        V3 gy = norm(add(mul(F, 0.6f), mul(U, 0.8f)));
        d.c[0] = c.x; d.c[1] = c.y; d.c[2] = c.z;
        d.gx[0] = R.x; d.gx[1] = R.y; d.gx[2] = R.z;
        d.gy[0] = gy.x; d.gy[1] = gy.y; d.gy[2] = gy.z;
        d.cell = 0.014f * ws;
    }
}

// ---- dual pistols
// With the DC-15s out, a second one goes in your left hand. The game has one weapon, so the right
// pistol stays the game's own and the left one fires through the game's ammunition directly -
// Ammunition.DoFire(Start, Aim), the call every shot ends in - from its own muzzle down its own
// barrel: real bolts, damage and the pistol's fire sound. It has its own battery that recharges
// like the game's. Like Halo: no grenades while dual wielding (the left trigger is the left gun),
// and no two-handed brace.
static float  g_leftCharge = -1.0f;                 // the left pistol's battery (-1 = not started: full)
static double g_leftNextShot = 0.0, g_leftShotT = -10.0;
static int    g_offCharge = -2, g_offRecharge = -2, g_offShotDelay = -2, g_offFireSound = -2;
static const int kOffMaxAmmo = 0x2D4;               // Ammunition.MaxAmmo
static bool StrHasI(const char* s, const char* w)
{
    for (; s && *s; ++s) { int i = 0; while (w[i] && s[i] && tolower((unsigned char)s[i]) == w[i]) ++i; if (!w[i]) return true; }
    return false;
}
// Dual-wield mode: the DC-15s is out (decides the controls - no grenades, no brace). It doesn't
// drop when the headset loses sight of the left controller for a moment, so the left trigger
// never turns back into the grenade button mid-fight.
static bool DualMode()
{
    if (!g_cfg.dualPistols || g_calib || g_scriptedNow || !Motion_Active() || VR_InScreenMode()) return false;
    if (strcmp(g_weaponName, "3P.DC15Attachment") != 0) return false;
    if (!g_weaponActor || GetTickCount() - g_weaponSeenMs > 1000) return false;
    if (g_ctrlState[0] && !strstr(g_ctrlState, "Walking")) return false;      // turret, panel, healing...
    return true;
}
// ...and the left pistol is there to draw / fire / aim: the left controller is tracked.
static bool DualActive()
{
    if (!DualMode() || GetTickCount() - g_weaponSeenMs > 300) return false;
    if (Scav_HandBusy(0)) return false;                    // that hand holds a scavenger droid
    if (Holster_On() && !g_lHold) return false;            // holsters: drawn from your other hip first
    const Hand& lh = g_hand[0];
    return lh.connected && lh.grip.valid && lh.aim.valid;
}
static void* DualAmmo()
{
    void* ammo = *(void**)((uint8_t*)g_weaponActor + kOffAmmoType);
    return ObjIs(ammo, "Ammo") ? ammo : nullptr;
}
static float AmmoMax(void* ammo) { int m = *(int*)((uint8_t*)ammo + kOffMaxAmmo); return (m > 0 && m < 10000) ? (float)m : 20.0f; }

static void DualUpdate(float dt)
{
    LeftFlashSetOff();                      // (a left shot's flash still to be set off: once its emitters are its own)
    bool on = DualMode();
    void* ammo = on ? DualAmmo() : nullptr;
    if (!ammo) on = false;
    static bool wasOn = false;
    if (on != wasOn) {
        wasOn = on;
        Log(on ? "Dual pistols: on - left trigger fires the left pistol (no grenades, no two-handed brace)" : "Dual pistols: off");
    }
    if (!on) return;
    bool leftThere = DualActive();          // left controller tracked: the battery recharges either way
    if (g_offCharge == -2) {
        auto look = [](void* obj, const char* cls, const char* name) {
            int o = UE2_PropOffsetIn(cls, name);
            if (o < 0x30 || o > 0x1000) o = UE2_PropOffsetOf(obj, name);
            return (o >= 0x30 && o <= 0x1000) ? o : -1;
        };
        g_offCharge    = look(ammo, "Inventory", "Charge");            if (g_offCharge < 0) g_offCharge = 0x294;   // from UpdateWeaponAmmo
        g_offRecharge  = look(ammo, "CTAmmoRecharging", "RechargeRate");
        g_offShotDelay = look(g_weaponActor, "Weapon", "ShotDelay");
        g_offFireSound = look(g_weaponActor, "Weapon", "FireSound");
        Log("Dual pistols: charge +0x%X, recharge rate %s, shot delay %s, fire sound %s", g_offCharge,
            g_offRecharge > 0 ? "found" : "not found (5/s)", g_offShotDelay > 0 ? "found" : "not found (0.3 s)", g_offFireSound > 0 ? "found" : "NOT found");
    }
    float mx = AmmoMax(ammo);
    float rate = g_offRecharge > 0 ? *(float*)((uint8_t*)ammo + g_offRecharge) : 5.0f;
    if (!(rate > 0.0f && rate < 1000.0f)) rate = 5.0f;
    if (g_leftCharge < 0.0f || g_leftCharge > mx) g_leftCharge = mx;
    g_leftCharge = fminf(mx, g_leftCharge + rate * dt);
    float delay = g_offShotDelay > 0 ? *(float*)((uint8_t*)g_weaponActor + g_offShotDelay) : 0.3f;
    if (!(delay >= 0.05f && delay <= 2.0f)) delay = 0.3f;

    double now = NowSec();
    if (!leftThere || !eLTrig.down || now < g_leftNextShot) return;
    const char* st = UE2_StateName(g_weaponActor);          // not while the pistols come out / go away
    if (st && *st && !StrHasI(st, "idle") && !StrHasI(st, "fire")) return;
    if (g_leftCharge < 1.0f) { if (eLTrig.pressed) Buzz(0, 600, 0.02); return; }

    V3 lF, lR, lU;                                          // (down the left pistol's barrel, as it's turned in your hand)
    if (!LeftAimAxes(lF, lR, lU)) return;
    V3 Fw = ToWorldDir(lF);
    V3 muzzle = add(ToWorldPos(g_hand[0].grip.pos), mul(Fw, MuzzleFwd()));
    if (!DrawnMuzzle(0, muzzle)) {   // from the end of the barrel you see (its middle; else the model's box)
        WeaponCfg* w = GetWeaponCfg(g_weaponName);
        V3 gF, gR, gU, gO;
        if (w->haveBox && w->mf >= 0 && w->mu >= 0 && GunWorldHand(w, 0, gF, gR, gU, gO)) {
            float k = w->scale * g_gameDS;
            muzzle = add(gO, add(mul(gF, (Reach(w, w->mf) + 1.0f) * k), mul(gU, 0.55f * Reach(w, w->mu) * k)));
        }
    }
    struct { FVector start; FRotator aim; uint8_t pad[96]; } parms = {};
    parms.start.X = muzzle.x; parms.start.Y = muzzle.y; parms.start.Z = muzzle.z;
    parms.aim.Yaw   = Norm16(ToRot(atan2f(Fw.y, Fw.x)));
    parms.aim.Pitch = Norm16(ToRot(atan2f(Fw.z, sqrtf(Fw.x * Fw.x + Fw.y * Fw.y))));
    parms.aim.Roll  = 0;
    // the shared ammo spends charge on every shot: this one is paid from the left battery instead
    float* gameCharge = (float*)((uint8_t*)ammo + g_offCharge);
    float saved = *gameCharge;
    *gameCharge = mx;
    g_leftFiring = true;                                     // (its shot measured against the left pistol's muzzle)
    bool ok = UE2_CallFunction(ammo, "DoFire", &parms);
    g_leftFiring = false;
    *gameCharge = saved;
    if (ok) LeftFlashFire(muzzle, Fw, ToWorldDir(lU));       // the pistol's own muzzle flash, at the left muzzle
    if (g_offFireSound > 0) {
        void* snd = *(void**)((uint8_t*)g_weaponActor + g_offFireSound);
        bool played = false;
        if (snd && !IsBadReadPtr(snd, 0x30)) { struct { void* s; uint8_t pad[32]; } ps = {}; ps.s = snd; played = UE2_CallFunction(g_weaponActor, "PlayOwnedSoundOnQueue", &ps); }
        static int sl = 0;
        if (sl++ < 2) { char sn[96] = ""; if (snd) UE2_ClassName(snd, sn, sizeof(sn)); Log("Dual pistols: left fire sound %s%s", snd ? sn : "(none set on the weapon)", played ? "" : " - not played"); }
    }
    g_leftCharge -= 1.0f;
    g_leftNextShot = now + delay;
    g_leftShotT = now;
    Buzz(0, 3500, 0.03);
    static int logs = 0;
    if (logs++ < 6) Log("Dual pistols: left pistol fired (%s; battery %.0f/%.0f, %.2f s between shots)",
                        ok ? "the game's DoFire" : "DoFire NOT found", g_leftCharge, mx, delay);
}

// The left pistol's pose for drawing the second model (same model the game holds, in your left hand).
bool Motion_LeftGunPose(FVector& loc, FRotator& rot)
{
    WeaponCfg* w = GetWeaponCfg(g_weaponName);
    if (!w->haveBox || w->mf < 0 || w->mu < 0) return false;
    if (!DualActive()) {
        // holsters: the second pistol hangs on your other hip until you take it (or is flying back there)
        V3 P, F, R, U;
        if (Holster_On() && DualMode() && HolsterPose(kSlotOtherHip, g_weaponActor, 0, P, F, R, U)) {
            AnchorPose(w, w->scale * g_gameDS, P, F, R, U, loc, rot);
            return true;
        }
        return false;
    }
    V3 Fw, Rw, Uw, origin;
    if (!GunWorldHand(w, 0, Fw, Rw, Uw, origin)) return false;
    loc.X = origin.x; loc.Y = origin.y; loc.Z = origin.z;
    V3 b = AxisVec(w->mf), u = AxisVec(w->mu), c = cross(b, u), FxU = cross(Fw, Uw);
    V3 X = add(add(mul(Fw, b.x), mul(Uw, u.x)), mul(FxU, c.x));
    V3 Z = add(add(mul(Fw, b.z), mul(Uw, u.z)), mul(FxU, c.z));
    rot = RotFromAxes(X, Z);
    return true;
}

// The ammo counters to draw: the gun in your hand, and the left pistol when dual wielding.
int Motion_GunDisplays(GunDisp d[2])
{
    if (!g_cfg.ammoCounter || !Motion_Active() || VR_InScreenMode() || g_scriptedNow) return 0;
    bool weaponFresh = g_weaponActor && GetTickCount() - g_weaponSeenMs < 300;
    if (!weaponFresh || strncmp(g_weaponName, "3P.", 3) != 0) return 0;
    WeaponCfg* w = GetWeaponCfg(g_weaponName);
    V3 F, R, U, O;
    if (!w->haveBox || w->mf < 0 || w->mu < 0) return 0;
    if (CounterGunDrawn(w)) return 0;                     // (its own display instead: Motion_GunCounters)
    if (KeptInHand()) return 0;                           // (the DC-17m's bare core, its blaster empty: nothing to count)
    if (IsBadReadPtr((uint8_t*)g_weaponActor + kOffAmmoType, 4)) return 0;
    void* ammo = *(void**)((uint8_t*)g_weaponActor + kOffAmmoType);
    if (!ObjIs(ammo, "Ammo")) return 0;
    static char logged[64] = "";
    if (strcmp(logged, w->name) != 0) {
        snprintf(logged, sizeof(logged), "%s", w->name);
        char ac[64] = ""; UE2_ClassName(ammo, ac, sizeof(ac));
        Log("Ammo counter: '%s' (%s, %d rounds) drawn on the gun in your hand", w->name, ac, *(int*)((uint8_t*)ammo + kOffAmmoAmount));
    }
    int n = 0;
    if (Holster_GunOut() && GunWorld(w, F, R, U, O)) {      // (holsters: not while it's in its holster)
        FillDisplay(d[n], w, F, R, U, O, ammo, -1.0f);
        {   // physical reload: the charge bar sits on the power cell - gone with it, and filling as a new one seats
            bool show; float fill;
            if (Reload_GunBar(show, fill)) { d[n].show[3] = show; d[n].off[3] = -0.5f * (1.0f - fill); }
        }
        ++n;
    }
    if (DualActive() && GunWorldHand(w, 0, F, R, U, O)) {
        FillDisplay(d[n], w, F, R, U, O, ammo, g_leftCharge >= 0.0f ? g_leftCharge / AmmoMax(ammo) : 1.0f);
        ++n;
    }
    return n;
}

// Muzzle flashes for the two pistols (dual wielding): where each barrel ends, and how long since it fired.
int Motion_MuzzleFlashes(float pos[2][3], float age[2])
{
    if (!DualActive()) return 0;
    WeaponCfg* w = GetWeaponCfg(g_weaponName);
    if (!w->haveBox || w->mf < 0) return 0;
    double now = NowSec();
    float k = w->scale * g_gameDS;
    int n = 0;
    for (int h = 1; h >= 0; --h) {
        V3 F, R, U, O;
        if (!GunWorldHand(w, h, F, R, U, O)) continue;
        V3 tip;                                          // (the muzzle measured on the model - its shots leave there)
        if (!DrawnMuzzle(h, tip)) tip = add(O, add(mul(F, (Reach(w, w->mf) + 0.5f) * k), mul(U, 0.55f * Reach(w, w->mu) * k)));
        pos[n][0] = tip.x; pos[n][1] = tip.y; pos[n][2] = tip.z;
        age[n] = (float)(now - (h == 1 ? g_rightShotT : g_leftShotT));
        ++n;
    }
    return n;
}

bool Motion_TwoHanded() { return g_twoHanded; }

// ======================================================================== physical reloading
// DC-17m blaster and sniper: the power cell is a real object. B on the gun hand ejects it - it slides out of
// the well on the left of the gun and drops to the floor. Squeeze the free hand's grip at your chest or belt
// to take a fresh one, bring it to the well and push it in: it locks home with a clack and the gun powers up
// (its charge bar fills). Until then the trigger only clicks. No bolt to rack - it's a blaster.
// Ammo stays the game's: Ammunition.AmmoAmount is everything you carry (the cell included), Weapon.ReloadCount
// the shots left in the clip. RCVR now owns ReloadCount: it mirrors your cell and never lets the game see 0,
// so the game never starts its own reload. A cell you eject puts its shots back in your reserve, as the game's
// own reload does; a new cell holds a full clip, or whatever is left.
static int OffRC()                                   // Weapon.ReloadCount (0x2E4 in this game's engine); -1 = unknown
{
    static int off = -1; static DWORD nextTry = 0;
    if (off < 0 && GetTickCount() >= nextTry) {
        int o = UE2_PropOffsetIn("Weapon", "ReloadCount");
        if (o >= 0x30 && o < 0x1000) off = o;
        else { nextTry = GetTickCount() + 5000; Log("Physical reload: Weapon.ReloadCount not found - reloading stays the game's own"); }
    }
    return off;
}
static int OffAmmoName()                             // Weapon.AmmoName (identifies the class defaults image)
{
    static int off = -2;
    if (off == -2) { int o = UE2_PropOffsetIn("Weapon", "AmmoName"); off = (o >= 0x30 && o < 0x1000) ? o : 0x2D4; }
    return off;
}
static const float kCellBone[3]    = { 9.428f, 7.982f, 5.616f };   // the Clip bone in the DC-17m model (exported axes)
// the cells' shapes relative to that bone (from the first-person models): centre, and the feed end (-y)
static const float kCellCentre[2][3] = { { 0.81f, 0.40f, 0.02f }, { 0.785f, -0.505f, 0.445f } };
static const float kCellTipY[2]      = { -5.87f, -4.62f };
static const float kCellStroke       = 4.0f;         // model units the cell travels into the well as it seats
// The DC-17m anti-armour launcher takes one round at a time: the tube on the left of the gun is loaded from behind.
// Its first-person model carries the round on an 'Ammo' bone - in the gun frame (exported axes) at kRoundSeat,
// pointing down the tube, its nose dipping 1 degree. In the game's reload animation the commando pinches the round
// at his fingertips, pointing along his fingers, brings it up behind the tube and pushes it in along the barrel.
static const float kRoundSeat[3]     = { 16.04f, 9.59f, 7.40f };
static const float kRoundDip         = -0.01745f;    // (sin 1 degree)
static const float kRoundStroke      = 16.9f;        // model units from the tube mouth to seated (the round's nose enters at x 8.74)
static bool IsRound(int kind) { return kind == 2; }
static bool IsCell(int kind) { return kind == 0 || kind == 1; }
// The Trandoshan guns (kinds 3 on) take the game's own magazines. Each one is the first-person model's magazine
// (art.cpp: the parts on its magazine bones, moved into the third-person model's frame relative to the
// magazine bone; exported axes, model units). Its place in the gun is that bone in the third-person model (before
// the model's socket fit), and it sits in your hand as the commando holds it in the game's reload animation at the
// moment it goes in: the bone's place and axes in the glove's own frame (x toward the fingers, y toward the pinky,
// z the back of the hand; glove units), measured from the animation.
//   LS-150 heavy repeater (TrandoshanRifle): a box magazine with its belt; held on the palm, pushed up into the
//   gun from below (the game's reload: dropped out of the bottom, the new one cradled from underneath and pushed home).
//   Trandoshan SMG (SMGAttachment): its clip lies in a channel on top of the gun at the back, under a latch hinged at
//   its front end. The game's reload swings the latch up (its hydraulics hiss), lifts the clip out, sets a new one
//   down into the channel from above and shuts the latch. The clip isn't part of the first-person model: the game
//   hangs its own clip model (TrandoshanUziClip) on the model's 'Clip' bone, and slides it 10.2 units forward as the
//   clip empties. Here: style 1 (below).
//   Trandoshan shotgun (ShotgunAttachment): 8 shells in a tube in its barrel assembly, seen through a window on its left
//   side. The game's reload rolls the whole barrel assembly over 91.5 degrees about its barrel (the window comes up on
//   top) and pushes the shells in one by one at the window's back end; each shot is pumped (the slide with its long
//   side handle, 10.5 units back and forward). Its shells are the game's own shell model (TrandoshanShotgunShell), on
//   the first-person model's 'shells' bone 2 units apart. Here: style 2 (below).
//   Concussion rifle (ConcussionRifleAttachment): a break-action. Its cell lies on top at the back, in the grip, and the
//   whole body breaks off the grip at a hinge over it: the game's reload slides the body 4.4 units forward, swings it
//   62 degrees down (the cell vents steam and rides up out of its seat), pulls the cell out backward, slides a new one
//   in from behind and swings the body back up. Its cell is the gun model's own (drawn apart). Here: style 3 (below).
//   Wookiee bowcaster (BowcasterAttachment): its magazine is a long bar lying in a channel on top of the gun. The game's
//   reload twists it (a click), it springs up out of the channel and flies off to the right, and a new one is laid in
//   from above, front end first, and pressed down. Its bar is the gun model's own (drawn apart). Here: style 4 (below).
//   Wookiee rocket launcher (RocketLauncherAttachment): its five rockets sit in a revolving drum on an axle at the front
//   of the gun, between two hoops; after each shot the rockets turn round once and on to the next one (the drum's frame
//   stays). The game's reload pulls back the catch behind the drum, which springs forward off the gun; the hand catches
//   it (refilled) and slides it back on, and the catch snaps shut. Its drum is the gun model's own (drawn apart, its
//   rockets one by one). Here: style 5 (below).
struct TrMag {
    const char* gun;            // part of the weapon's name
    const char* item;           // for the log
    float seat[3];              // the magazine bone in the third-person model
    float lo[3], hi[3];         // its bounds (belt included), relative to the bone
    float tip[3];               // the feed end: the middle of the top of the box
    float hold[3], hx[3], hy[3], hz[3];   // in the free hand: the bone and its x / y / z axes in the glove's frame
    float stroke;               // model units it rides up the well before it locks
    float curl[3];              // the hand round it: thumb, index, grip (the animation's fingers)
    int   hide;                 // mesh filter mode that leaves the gun's own magazine out (main.cpp MagPiece)
    const char *sEject, *sEngage, *sSeat, *sLand;   // the game's own reload sounds for that gun
    float feed;                 // the way it goes in, along the gun's up axis: +1 up into the gun, -1 down onto it
    int   style;                // 0 a magazine of the third-person model's own; 1 the SMG's: the game's clip model,
                                // drawn apart (sliding as it empties), a latch over it, its sounds cut from one recording;
                                // 2 the shotgun's shells: one at a time into its rolled-over barrel assembly, pumped;
                                // 3 the concussion rifle's cell: the gun model's own, slid in from behind once it's broken open;
                                // 4 the bowcaster's magazine bar: the gun model's own, laid into its channel on top;
                                // 5 the rocket launcher's drum: the gun model's own, its rockets drawn one by one (as many as it
                                //   holds, turning round to the next after each shot), slid onto its axle
};
static const TrMag kTrMags[] = {
    { "TrandoshanRifle", "heavy repeater magazine", { 11.305f, 5.137f, -32.589f },
      { -5.32f, -16.95f, -10.07f }, { 5.46f, 4.91f, 27.63f }, { 0.07f, -6.06f, 10.6f },
      { 5.507f, -7.906f, -10.873f }, { 0.9373f, 0.2624f, 0.2296f }, { 0.1847f, -0.9322f, 0.3112f }, { 0.2956f, -0.2492f, -0.9222f },
      7.0f, { 0.0f, 0.33f, 0.27f }, 4,
      "GEN_Sound.Foley_Movement.fol_GEN_TransRifleReload_02",     // (the game's reload: the magazine drops out)
      "GEN_Sound.Foley_Movement.fol_GEN_TransRifleReload_08",     // the belt rattling into the gun
      "GEN_Sound.Foley_Movement.fol_GEN_TransRifleReload_06",     // ...and the magazine pushed home
      "GEN_Sound.Foley_Movement.shells_large",                    // the old one landing
      1.0f, 0 },
    // the SMG's clip: its bone at rest (a full clip) in the third-person model; held from above, palm on its top,
    // fingers round its sides, and lowered into the channel (the game's reload, frames 37-39)
    { "SMGAttachment", "SMG clip", { -4.087f, 0.100f, 8.767f },
      { -7.78f, -3.37f, -2.17f }, { 9.42f, 3.24f, 2.34f }, { 0.82f, -0.07f, -2.17f },
      { 5.480f, 0.306f, -4.695f }, { -0.1549f, 0.8979f, 0.4120f }, { -0.9845f, -0.1057f, -0.1398f }, { -0.0820f, -0.4273f, 0.9004f },
      5.0f, { 0.50f, 0.35f, 0.45f }, 11,
      "GEN_Sound.Foley_Movement.fol_GEN_TransRifleReload_02",     // (only if its own recording can't be read: see Smg*)
      "",
      "GEN_Sound.Foley_Movement.fol_GEN_TransRifleReload_06",
      "GEN_Sound.Foley_Movement.shells_small",                    // the old one landing (the game's own reload has it)
      -1.0f, 1 },
    // the shotgun's shell: its place is the window's back end, where the game's reload pushes each one in (shell 8's
    // place - from there it slides forward along the tube); held pinched at its top, as the hand is then (frames 38-42)
    { "ShotgunAttachment", "shotgun shell", { 11.336f, 3.674f, 5.357f },
      { -2.58f, -1.28f, -2.54f }, { 2.54f, 1.28f, 2.54f }, { -2.58f, 0.0f, 0.0f },
      { 7.324f, -5.079f, -6.66f }, { -0.0339f, 0.5256f, 0.85f }, { 0.1178f, -0.8425f, 0.5257f }, { 0.9925f, 0.118f, -0.0334f },
      2.6f, { 0.55f, 0.50f, 0.80f }, 14,
      "GEN_Sound.Foley_Movement.fol_GEN_shotgunReloadSeq_02",     // the barrel assembly rolling over
      "GEN_Sound.Foley_Movement.fol_GEN_shotgunReloadSeq_05",     // a shell entering the window
      "GEN_Sound.Foley_Movement.fol_GEN_shotgunReloadSeq_04",     // ...and clicking into the tube
      "GEN_Sound.Foley_Movement.shells_small",                    // a live one landing
      -1.0f, 2 },
    // the concussion rifle's cell: its place is its bone (the first-person model's 'piston') in the gun, shut; while the
    // gun is broken open it rides 2.1 units up out of its seat, and goes in from behind along the gun, nose first. Held in
    // the fist across the palm, its nose toward the little finger, as the hand brings a new one in (frames 56-78)
    { "ConcussionRifle", "concussion cell", { 4.164f, 0.139f, 7.426f },
      { 0.08f, -3.46f, -3.16f }, { 10.9f, 3.24f, 3.62f }, { 10.9f, -0.11f, 0.23f },
      { 4.140f, -1.872f, -9.525f }, { 0.3936f, 0.9026f, -0.1745f }, { -0.9191f, 0.3906f, -0.0524f }, { 0.0208f, 0.181f, 0.9833f },
      8.0f, { 0.45f, 0.50f, 0.45f }, 18,
      "GEN_Sound.Foley_Movement.fol_GEN_concRflRldSeq_02",        // (whole, if its parts can't be read: CcSound)
      "",
      "GEN_Sound.Foley_Movement.fol_GEN_concRflRldSeq_03",
      "",                                                          // (landing: the power cell's)
      0.0f, 3 },
    // the bowcaster's magazine bar: its place is its bone (the first-person model's 'shell') in the channel on top of the
    // gun; held in the fist across the palm, its front toward the little finger, as the hand brings a new one in (frames
    // 28-32), and laid in from above
    { "Bowcaster", "bowcaster magazine", { 27.48f, -0.2f, 10.41f },
      { -20.01f, -2.22f, -2.72f }, { 15.46f, 2.62f, 1.73f }, { -2.27f, 0.2f, -0.5f },
      { 6.467f, 3.129f, -3.469f }, { 0.0128f, 0.9977f, 0.0673f }, { -0.9753f, -0.0024f, 0.2211f }, { 0.2207f, -0.0684f, 0.9729f },
      0.0f, { 0.45f, 0.50f, 0.50f }, 22,
      "GEN_Sound.Foley_Movement.fol_GEN_bowcastRldSeq_01",       // (whole, if its parts can't be read: BcSound)
      "",
      "GEN_Sound.Foley_Movement.fol_GEN_bowcastRldSeq_02",
      "GEN_Sound.Foley_Movement.shells_large",                    // the old one landing (the game's own reload has it)
      0.0f, 4 },
    // the rocket launcher's drum: its place is the middle of its axle, between its two hoops; held by the bar along its
    // left side, the axle across the palm and its top toward the fingers, as the hand brings it back in (frames 28-32)
    { "RocketLauncher", "rocket drum", { 23.66f, 0.0f, 20.0f },
      { -30.98f, -15.79f, -14.71f }, { 16.13f, 15.79f, 14.63f }, { 0.0f, 0.0f, 0.0f },
      { 13.074f, -1.681f, -14.375f }, { -0.0478f, 0.989f, -0.1401f }, { -0.0789f, 0.1361f, 0.9875f }, { 0.9957f, 0.0583f, 0.0715f },
      0.0f, { 0.50f, 0.60f, 0.60f }, 24,
      "GEN_Sound.Foley_Movement.fol_GEN_rocketRldSeq_02",        // its catch let go: a click-clack
      "",
      "GEN_Sound.Foley_Movement.fol_GEN_rocketRldSeq_04",        // a new one slid home, the catch snapping shut
      "GEN_Sound.Impacts_Explos.imp_RAS_metalHit_md_02",          // the old one landing: a heavy metal clunk
      0.0f, 5 },
};
static const int kNumTrMags = (int)(sizeof(kTrMags) / sizeof(kTrMags[0]));
static const TrMag* TrMagOf(int kind) { return (kind >= 3 && kind - 3 < kNumTrMags) ? &kTrMags[kind - 3] : nullptr; }
static bool IsSmgClip(int kind) { const TrMag* t = TrMagOf(kind); return t && t->style == 1; }
static bool IsSgShell(int kind) { const TrMag* t = TrMagOf(kind); return t && t->style == 2; }
static bool IsCcCell(int kind) { const TrMag* t = TrMagOf(kind); return t && t->style == 3; }
static bool IsBcShell(int kind) { const TrMag* t = TrMagOf(kind); return t && t->style == 4; }
static bool IsRlDrum(int kind) { const TrMag* t = TrMagOf(kind); return t && t->style == 5; }
static void* CcMesh();
static void* BcMesh();
static bool HolsterDrawn(int kind)                  // drawn as the game's own models (the canvas hook), not baked (hands.cpp)
{                                                   // (the concussion cell baked only if its gun's model can't be cut or found;
                                                    //  a rocket drum has no baked model: never baked)
    return IsSmgClip(kind) || (IsCcCell(kind) && RCVR_CcCutOK() && CcMesh()) || (IsBcShell(kind) && RCVR_BcCutOK() && BcMesh()) ||
           IsRlDrum(kind);
}
static const char* ItemName(int kind)
{
    if (const TrMag* t = TrMagOf(kind)) return t->item;
    return kind == 2 ? "anti-armour round" : "power cell";
}

struct CellRec { void* weapon; int kind; bool init, in; int rounds, clip, lastWritten; double seatT, usedT; char name[64];
                 // DC-17m blaster: left-side charging handle locked forward when empty (BlasterChargingHandle)
                 bool boltLocked; float boltPos;
                 // the SMG: its latch (degrees up, 0 shut) and where it's swinging to, the clip about to pop, the steam
                 float latch, latchFrom, latchTo, latchDur, pushOff; double latchT0, popAt, steamAt; bool latchPush, shutSound;
                 // the shotgun: its barrel assembly rolled over (degrees, 0 shut) and where it's rolling to; its pump slide
                 // (model units back) and whether this stroke has been all the way back; a shell in its chamber, a spent
                 // case in it; the last shell loaded (sliding along the tube), the spent case landing
                 float roll, rollFrom, rollTo, rollDur, rollOff, pump, loadX; double rollT0, loadT, landAt; bool rollPush, lockSound,
                 pumpBack, chambered, spent; DWORD shotMs;
                 // the rocket launcher: its rockets turning round after a shot - from this many degrees back, since then; when
                 // its second lock-on's salvo was let go (its rockets leave ~0.4 s later), its lock-on and the ammo you had
                 // at the last game tick
                 float spinFrom; double spinT0; bool spinClick; double salvoT; bool lockWas; int prevTotal; unsigned tickSeen; };
static CellRec g_cells[6];
static int     g_numCells = 0;

enum { HC_NONE, HC_HELD, HC_ENGAGED };
static int    g_hcState = HC_NONE;                   // the free hand's cell
static int    g_hcKind = 0;
static float  g_hcDepth = 0.0f;                      // engaged: world units into the well (stroke = home)
static double g_hcSnapT = -10.0, g_hcFreeT = -10.0;  // when it snapped onto the well / the hand last let go
static V3     g_hcO, g_hcF, g_hcR, g_hcU;            // the cell as last drawn (for dropping it)
static float  g_hcK = 0.0f;

struct Loose { int kind; V3 o, F, R, U, vel, w; float k, fill, floorZ; double t0; bool haveFloor, rest, sounded; };
static Loose g_loose[8];
static int   g_numLoose = 0;

static bool g_smgSteamReq = false;                  // the SMG: spawn its latch's steam next game tick (Smg_GameTick)
static bool g_ccSteamReq = false;                   // the concussion rifle: its cell seat's steam, next game tick (Cc_GameTick)
static float g_catchFeedL[3] = { 1.0f, 0.0f, 0.0f }; // a concussion cell or bowcaster bar caught near its place rides in along
static float g_catchFeedS = 0.0f;                   //  this line (toward it; in the seat's F, R, U - it turns with the gun), from
                                                    //  this far out (world units)
static float g_catchAlign = 0.0f;                   // ...how far one near its place has turned in your hand to line up with it
static V3    g_catchSlide = { 0.0f, 0.0f, 0.0f };  // ...and one let go of on its way in: where it was (from its seat, in the
static double g_catchSlideT0 = -10.0;               //  seat's F, R, U), sliding home over a tenth of a second from then
// the shotgun
static bool  g_sgCaseReq = false;                   // spawn a spent case's effect next game tick (Sg_GameTick)
static bool  g_sgClear = true;                      // the shell in your hand may go in (after one, lift it out of the window)
static bool  g_sgHold = false;                      // the free hand has the pump (braced on the gun; or gripping its handle)
static bool  g_sgFree = false;                      // the slide pulled free of its rest: it follows the hand
static float g_sgAnchor = 0.0f;                     // at rest: where the hand holds it (model units along the gun); free:
                                                    //  where the hand would have it home
static float g_sgVel = 0.0f, g_sgPrevX = 0.0f;      // the hand's speed back along the gun (m/s, smoothed) and its last x
static double g_sgHoldT = 0.0;                      // when the hand took hold
static float g_sgFeel = 0.0f;                       // the slide's travel since its last friction tick
float g_sgPumpM = 0.0f;                             // the slide back (metres) - the handle goes with it (LeftHandleVec)...
float g_sgPumpW = 0.0f;                             // ...(world units: the support hand on it)
void* g_sgPumpCfg = nullptr;                        // ...on this gun (its WeaponCfg)
static bool  g_sgTrigWait = false;                  // pumped with the trigger held: let it go before the next shot
static void* g_sgCockSnd = nullptr;                 // the game's pump and case sounds (its fire animation's own are let go:
static void* g_sgCaseSnd = nullptr;                 //  Sg_DropGameSound) - found outside the sound hook
static void Reload_Reset()
{
    g_numCells = 0; g_numLoose = 0; g_hcState = HC_NONE; g_braceBlock = false; g_smgSteamReq = false;
    g_sgCaseReq = false; g_sgClear = true; g_sgHold = false; g_sgFree = false; g_sgAnchor = 0.0f; g_sgVel = 0.0f; g_sgFeel = 0.0f; g_sgPumpM = 0.0f; g_sgPumpW = 0.0f; g_sgPumpCfg = nullptr;
    g_sgTrigWait = false; g_sgCockSnd = nullptr; g_sgCaseSnd = nullptr; g_ccSteamReq = false; g_catchAlign = 0.0f; g_catchFeedS = 0.0f; g_catchSlideT0 = -10.0;
    RCVR_ClearMagFilter(); UE2_ForgetSoundMisses();
}
static void Snd(const char* path)
{
    void* a = (g_weaponActor && GetTickCount() - g_weaponSeenMs < 1000) ? g_weaponActor : g_viewActor;   // the gun, like its own reload sounds
    if (!a || !path || !*path) return;
    bool ok = UE2_PlaySound(a, path, false);
    static int logs = 0;
    if (!ok && logs++ < 6) Log("Physical reload: sound %s could not be played", path);
}
// A gun's own sound, or the generic one if the game can't find it.
static const char* SndOr(const char* own, const char* generic) { return UE2_FindSound(own) ? own : generic; }

// ---- the Trandoshan SMG (style 1): its latch and clip, in its third-person model's frame (exported axes, model units)
static const float kSmgHinge[3]   = { 19.78f, 0.04f, 12.0f };   // the latch's hinge: its front end
static const float kSmgLatchOpen  = 73.6f;                      // degrees: how far it swings up (the game's own)
static const float kSmgLatchLen   = 18.9f;                      // hinge to its back edge
static const float kSmgLatchHalfW = 3.2f;
static const float kSmgClipTravel = 10.2f;                      // the clip slides this far forward as it empties
static const float kSmgSteam[2][3] = { { 14.63f, -3.0f, 16.51f }, { 14.63f, 3.0f, 16.51f } };   // hydraulic vents (open):
                                                                // out to the right, out to the left
// Its reload is one recording (fol_GEN_uziReload_01, 2.17 s) - the parts of it, in seconds:
static const float kSmgSndOpen[2]  = { 0.08f, 0.40f };          // the latch swings up, hydraulics hissing
static const float kSmgSndOut[2]   = { 0.43f, 0.64f };          // the clip lifted out
static const float kSmgSndIn[2]    = { 1.43f, 1.65f };          // a new one dropped into the channel
static const float kSmgSndShut[2]  = { 1.67f, 1.98f };          // the latch shut
static const float kSmgPopDelay    = 0.37f;                     // B: the clip springs out where the recording has it
static float SmgShift(const CellRec* c)                          // model units the clip has slid forward (shots fired)
{
    if (!c || c->clip <= 0) return 0.0f;
    float f = (float)(c->clip - (c->rounds < 0 ? 0 : c->rounds)) / (float)c->clip;
    return kSmgClipTravel * (f < 0.0f ? 0.0f : f > 1.0f ? 1.0f : f);
}
// ---- the Trandoshan shotgun (style 2): its pump slide and its rolling barrel assembly (third-person model frame,
// exported axes, model units - measured from the game's first-person model and its reload / fire animations)
static const float kSgPivot[3]    = { 9.81f, -3.41f, 4.69f };     // the barrel assembly rolls about the main barrel's axis
static const float kSgOpen        = 91.5f;                         // degrees it rolls over (its left side, the window, comes up)
static const float kSgStroke      = 10.47f;                        // the pump slide's travel back
static const float kSgSlot0[3]    = { 27.865f, 3.703f, 5.055f };   // the front shell in the window...
static const float kSgSlotStep[3] = { -2.3613f, -0.0041f, 0.0431f };   // ...and each next one, back to the window's end
static const int   kSgSlots       = 8;
static const float kSgEjectPt[3]  = { 21.4f, 0.0f, 6.29f };       // where a spent case comes out (the game's: muzzle - 35)
static const float kSgHandleX[2]  = { 35.0f, 44.5f };              // the slide's side handle: along the gun...
static const float kSgHandleR[2]  = { 10.0f, 31.5f };              // ...and out from the roll axis (root to tip)
// The slide rests until a tug pulls it free: the hand that far back (metres) and moving back that fast (m/s) - firmer
// with a live shell chambered (the action locked, as a pump gun's is until it fires) than with a spent case or none
static const float kSgTugLocked[2] = { 0.025f, 0.35f };
static const float kSgTugFree[2]   = { 0.010f, 0.10f };
static const double kSgSettle      = 0.35;                         // s after taking hold before it can be pulled free
static const float kSgSndBack[2]  = { 0.04f, 0.33f };              // fol_GEN_shotgunCock_01 (0.68 s): the slide back...
static const float kSgSndFwd[2]   = { 0.34f, 0.60f };              // ...and forward
static const char* const kSgCock     = "GEN_Sound.Foley_Movement.fol_GEN_shotgunCock_01";
static const char* const kSgShut1    = "GEN_Sound.Foley_Movement.fol_GEN_shotgunReloadSeq_06";   // rolling back down...
static const char* const kSgShut2    = "GEN_Sound.Foley_Movement.fol_GEN_shotgunReloadSeq_07";   // ...and locking
static const char* const kSgCaseLand = "GEN_Sound.Foley_Movement.shells_large";                  // a spent case landing
// Shells in the tube (the window shows them; one more may be in the chamber).
static int SgTube(const CellRec* c) { int n = c->rounds - (c->chambered ? 1 : 0); return n < 0 ? 0 : n > kSgSlots ? kSgSlots : n; }
static V3  SgSlot(int i) { return v3(kSgSlot0[0] + kSgSlotStep[0] * i, kSgSlot0[1] + kSgSlotStep[1] * i, kSgSlot0[2] + kSgSlotStep[2] * i); }
// A part of the SMG's own reload recording through RCVR's audio (audio.cpp); if that can't be read, the game's
// `fallback` sound whole.
static int SmgAudio()
{
    static int id = -2;
    if (id == -2) id = Audio_Load("fol_GEN_uziReload_01");      // (read on a thread: the game's whole sounds until then)
    return id;
}
static void SmgSound(const float* part, const char* fallback)
{
    int id = SmgAudio();
    if (!Audio_Ready(id) || !Audio_PlayPart(id, part[0], part[1], g_cfg.smgReloadVolume)) Snd(SndOr(fallback, g_cfg.sndSeat));
}
// ---- the concussion rifle (style 3): its body breaking open off its grip (third-person model frame, exported axes,
// model units - measured from the game's first-person model and its reload animation)
static const float kCcHinge[3]   = { 5.80f, 0.58f, 7.24f };      // the body's hinge (its 'Reload' bone), shut...
static const float kCcSlide      = 4.37f;                         // ...which slides this far forward, unlatching, over the
static const float kCcSlideDeg   = 12.0f;                         //  first degrees of its swing...
static const float kCcOpen       = 62.0f;                         // ...as the body swings down about it (degrees)
static const float kCcLift       = 2.1f;                          // the cell rides up out of its seat as it opens
static const float kCcCellMid[3] = { 5.45f, -0.11f, 0.23f };      // the middle of the cell (its bone's frame)
static const float kCcSteam[3]   = { 14.2f, 5.1f, 2.4f };         // its seat's vent (the game's steam: the cell bone + 10,5,-5)
static const char* const kCcRec[4] = { "fol_GEN_concRflRldSeq_01", "fol_GEN_concRflRldSeq_02", "fol_GEN_concRflRldSeq_03",
                                       "fol_GEN_concRflRldSeq_04" };
// Parts of the game's reload recordings (which, from - to, seconds), played through RCVR's audio as you do each step:
struct CcPart { int rec; float t0, t1; };
static const CcPart kCcSndOpen  = { 0, 0.33f, 0.80f };            // unlatching: a click, then the body's clunk forward
static const CcPart kCcSndPop   = { 1, 0.10f, 0.64f };            // the cell springing up out of its seat
static const CcPart kCcSndSlide = { 2, 0.24f, 0.50f };            // a new one sliding in...
static const CcPart kCcSndSeat  = { 2, 0.49f, 0.95f };            // ...and seating
static int CcAudio(int rec)
{
    static int id[3] = { -2, -2, -2 };
    if (rec < 0 || rec > 2) return -1;
    if (id[rec] == -2) id[rec] = Audio_Load(kCcRec[rec]);        // (read on a thread: the game's whole sounds until then)
    return id[rec];
}
static void CcSound(const CcPart& p, bool wholeIfNot)          // (if the part can't be played: the game's whole recording
{                                                               //  - or, for a part whose recording has more in it, nothing)
    int id = CcAudio(p.rec);
    if (Audio_Ready(id) && Audio_PlayPart(id, p.t0, p.t1, g_cfg.ccReloadVolume)) return;
    if (!wholeIfNot) return;
    char path[96]; snprintf(path, sizeof(path), "GEN_Sound.Foley_Movement.%s", kCcRec[p.rec]);
    Snd(SndOr(path, g_cfg.sndSeat));
}
// ---- the Wookiee bowcaster (style 4): its magazine bar in the channel on top of it (exported axes, model units, the
// bar's bone - its TrMag seat - at 27.48, -0.2, 10.41)
static const float  kBcShellMid[3] = { -2.27f, 0.2f, -0.5f };    // the middle of the bar (its bone's frame)
static const float  kSmgClipMid[3] = { 0.82f, -0.07f, 0.09f };   // the middle of the SMG's clip (its bone's frame: its bounds' middle)
static const float  kBcTwist       = 40.0f;                       // B lets its catch go: it twists in its channel (degrees, about
static const double kBcPopDelay    = 0.20;                        //  its length) and springs out this long after (seconds)
static const char* const kBcRec[2] = { "fol_GEN_bowcastRldSeq_01", "fol_GEN_bowcastRldSeq_02" };
static const CcPart kBcSndPop  = { 0, 0.0f, 0.92f };              // the catch, the twist and the bar springing out (the whole
                                                                   //  recording: the game plays it as its reload starts)
static const CcPart kBcSndSeat = { 1, 0.07f, 0.82f };             // a new one pressed home: a clack
static int BcAudio(int rec)
{
    static int id[2] = { -2, -2 };
    if (rec < 0 || rec > 1) return -1;
    if (id[rec] == -2) id[rec] = Audio_Load(kBcRec[rec]);        // (read on a thread: the game's whole sounds until then)
    return id[rec];
}
static void BcSound(const CcPart& p, bool wholeIfNot)
{
    int id = BcAudio(p.rec);
    if (Audio_Ready(id) && Audio_PlayPart(id, p.t0, p.t1, g_cfg.bcReloadVolume)) return;
    if (!wholeIfNot) return;
    char path[96]; snprintf(path, sizeof(path), "GEN_Sound.Foley_Movement.%s", kBcRec[p.rec]);
    Snd(SndOr(path, g_cfg.sndSeat));
}
// ---- the Wookiee rocket launcher (style 5): its revolving drum (exported axes, model units). Its TrMag seat is the middle
// of its axle (23.66, 0, 20), which runs along the gun; the drum's five tubes are round it 72 degrees apart, the first at
// the bottom. Its rockets are drawn as the bottom one turned about the axle: the one in the bottom tube (the next to go)
// first, then round the way the drum turns (a turn of the drum takes the gun's left side up: its lower right tube comes
// to the bottom - the order the game's own first-person drum fires them in).
static const float  kRlDrumMid[3] = { 0.0f, 0.0f, 0.0f };    // (the drum is caught by its middle: its seat)
static const float  kRlSlide      = 14.0f;                    // B lets its catch go: the drum slides this far forward, clear
static const double kRlPopDelay   = 0.22;                     //  of the catch, over this long - and comes away
static const float  kRlSpinDur    = 1.2f;                     // after a shot its rockets turn once round and on to the next
static const char* const kRlRattle = "GEN_Sound.Foley_Movement.fol_GEN_rocketRldSeq_03";   // the drum rattling off its axle
static const TrMag* RlMag() { for (int i = 0; i < kNumTrMags; ++i) if (kTrMags[i].style == 5) return &kTrMags[i]; return nullptr; }
// How far back (degrees) its rockets are from their places, turning on to them after a shot.
static float RlSpinNow(const CellRec* c)
{
    if (!c || c->spinT0 <= 0.0) return 0.0f;
    float t = (float)((NowSec() - c->spinT0) / kRlSpinDur);
    if (!(t >= 0.0f) || t >= 1.0f) return 0.0f;
    float r = 1.0f - t;
    return c->spinFrom * r * r * r;                            // (quick, then easing into place)
}
// `fired` rockets have gone: the rest turn once round and on that many tubes, to the next one.
static void RlSpin(CellRec* c, int fired)
{
    if (fired <= 0) return;
    float from = RlSpinNow(c) - 72.0f * (float)fired - 360.0f;
    while (from < -1080.0f) from += 360.0f;                    // (never more than three turns to go - whole turns off: the
                                                               //  rockets stay where they are)
    c->spinFrom = from; c->spinT0 = NowSec(); c->spinClick = true;
}
// Its weapon's own properties (CTInventory.RocketLauncher), looked up the first time one is about: its five rocket
// shells on the first-person gun (HomingAmmoA - E) with Actor.bHidden, and its second lock-on (bSecondLockOn).
struct RlOffs { bool ok; int shell[5], hidOff, lockOff; uint32_t hidMask, lockMask;
                int lockRet, tgtOff, lock1Off, elapsedOff, timerOff; uint32_t tgtMask, lock1Mask; };   // (its lock-on, as the helmet shows it)
static RlOffs   g_rlo = {};
static bool     g_rloTried = false;
static DWORD    g_rloNextTry = 0;
static bool RlIsLauncher(void* w)                                  // the rocket launcher itself (by its class, cached)
{
    if (!w || !UE2_IsLive(w) || IsBadReadPtr((uint8_t*)w + 0x24, 4)) return false;
    void* cls = *(void**)((uint8_t*)w + 0x24);                     // (UObject::Class)
    static void* lastCls = nullptr; static unsigned lastGen = 0; static bool lastIs = false;
    if (cls != lastCls || lastGen != UE2_ObjectsGen()) {
        char cn[64] = ""; UE2_ClassName(w, cn, sizeof(cn));
        lastCls = cls; lastGen = UE2_ObjectsGen(); lastIs = strcmp(cn, "RocketLauncher") == 0;
    }
    return lastIs;
}
static bool RlOffsets()
{
    if (g_rlo.ok) return true;
    if (g_rloTried && (int)(GetTickCount() - g_rloNextTry) < 0) return false;
    g_rloTried = true; g_rloNextTry = GetTickCount() + 15000;
    RlOffs o = {};
    static const char* const nm[5] = { "HomingAmmoA", "HomingAmmoB", "HomingAmmoC", "HomingAmmoD", "HomingAmmoE" };
    int found = 0;
    for (int i = 0; i < 5; ++i) {
        int off = UE2_PropOffsetIn("RocketLauncher", nm[i]);
        o.shell[i] = (off >= 0x28 && off < 0x1000) ? off : -1;
        found += o.shell[i] >= 0;
    }
    if (!UE2_BoolProp("Actor", "bHidden", o.hidOff, o.hidMask)) found = 0;
    if (!UE2_BoolProp("RocketLauncher", "bSecondLockOn", o.lockOff, o.lockMask)) o.lockOff = -1;
    // its lock-on as the helmet shows it: the ring (LockReticle), locking on (bTargeting: ElapsedTargetingTime of
    // TargetingTimer), locked on (bTargetLockOn)
    auto offIn = [](const char* nm) { int v = UE2_PropOffsetIn("RocketLauncher", nm); return (v >= 0x28 && v < 0x1000) ? v : -1; };
    o.lockRet = offIn("LockReticle"); o.elapsedOff = offIn("ElapsedTargetingTime"); o.timerOff = offIn("TargetingTimer");
    if (!UE2_BoolProp("RocketLauncher", "bTargeting", o.tgtOff, o.tgtMask)) o.tgtOff = -1;
    if (!UE2_BoolProp("RocketLauncher", "bTargetLockOn", o.lock1Off, o.lock1Mask)) o.lock1Off = -1;
    o.ok = found > 0 || o.lockOff >= 0 || o.lockRet >= 0;
    if (o.ok) {
        g_rlo = o;
        Log("Rocket launcher: %d of its first-person rocket shells %s; its second lock-on %s", found,
            found ? "found (hidden in VR: your hand's gun shows its own rockets)" : "NOT found",
            o.lockOff >= 0 ? "found" : "NOT found - its salvo may take up to 4 more rockets from your reserve");
        Log("Rocket launcher: its lock-on ring %s; locking on %s, locked on %s", o.lockRet >= 0 ? "found (taken off the middle of your view)" : "NOT found",
            o.tgtOff >= 0 && o.elapsedOff >= 0 && o.timerOff >= 0 ? "found" : "NOT found", o.lock1Off >= 0 ? "found" : "NOT found");
    } else Log("Rocket launcher: its properties weren't found");
    return o.ok;
}
// Its second lock-on is set (the trigger let go now looses every rocket in the drum at once).
static bool RlSecondLock(void* w)
{
    if (!RlIsLauncher(w) || !RlOffsets() || g_rlo.lockOff < 0) return false;
    return (*(uint32_t*)((uint8_t*)w + g_rlo.lockOff) & g_rlo.lockMask) != 0;
}
static int RlLockReticleOff() { return RlOffsets() ? g_rlo.lockRet : -1; }
// Its lock-on, as the helmet shows it round the middle of your view - a ring at twice its size, at half strength in the
// crosshair's colour, shrinking to its own size as a lock-on nears (the trigger held on an enemy), light red once it's
// locked on and flashing once it's locked on a second time - shown round your gun's crosshair instead: the ring's size
// (times the crosshair's) and colour. False: not the rocket launcher (or its lock-on can't be read). locking: a lock-on
// is under way or made (not just the launcher out) - with the crosshair off, the ring shows only then.
static bool RlLockRing(void* w, uint32_t baseCol, float& ring, uint32_t& col, bool* locking)
{
    ring = 0.0f; col = 0;
    if (locking) *locking = false;
    if (!RlIsLauncher(w) || !RlOffsets()) return false;
    const uint8_t* p = (const uint8_t*)w;
    auto flag = [&](int off, uint32_t mask) { return off >= 0 && (*(const uint32_t*)(p + off) & mask) != 0; };
    bool second = flag(g_rlo.lockOff, g_rlo.lockMask), first = flag(g_rlo.lock1Off, g_rlo.lock1Mask);
    if (second || first) {                                       // locked on: its own size, light red (flashing: twice)
        uint32_t a = second ? (sinf((float)fmod(NowSec(), 1000.0) * 20.0f) >= 0.0f ? 0xFFu : 0x91u) : 0xDCu;
        ring = 1.9f; col = (a << 24) | 0xFF8282u;
        if (locking) *locking = true;
        return true;
    }
    float t = 0.0f;                                              // locking on: how near (0 - 1)
    if (flag(g_rlo.tgtOff, g_rlo.tgtMask) && g_rlo.elapsedOff >= 0 && g_rlo.timerOff >= 0) {
        float el = *(const float*)(p + g_rlo.elapsedOff), tm = *(const float*)(p + g_rlo.timerOff);
        if (tm > 0.01f && el == el) t = el / tm < 0.0f ? 0.0f : el / tm > 1.0f ? 1.0f : el / tm;
        if (locking) *locking = t > 0.0f;
    }
    ring = 1.9f * (1.0f + 0.6f * (1.0f - t));                     // (as the helmet's: 2 shrinking to 1.25)
    col = (((baseCol >> 24) / 2) << 24) | (baseCol & 0xFFFFFFu);
    return true;
}
// Its salvo let go and its rockets not yet gone: they leave with its Fire2 animation's FireWeapon (0.4 s on) - as long
// as the gun is still firing (state NormalFire: a grenade, a swing or putting it away cut it short, and no more come).
static bool RlSalvoPending(const CellRec* c)
{
    if (!c || !(NowSec() - c->salvoT < 2.0)) return false;
    const char* st = UE2_IsLive(c->weapon) ? UE2_StateName(c->weapon) : nullptr;
    return st && _stricmp(st, "NormalFire") == 0;
}
// ...from the drum in the gun, which mustn't come off before they've gone and RCVR has counted them (for half a second
// whatever the gun's state: should a grenade or a swing not stop the salvo, its rockets still leave from the drum).
static bool RlSalvoGoing(const CellRec* c)
{
    return c && (NowSec() - c->salvoT < 0.5 || RlSalvoPending(c)) && (RlSecondLock(c->weapon) || c->lockWas);
}
// Its own rocket shells, hung on its first-person gun (which VR doesn't draw): hidden while RCVR draws it in your hand,
// or they'd hang where the game puts that gun. (The game shows them again as it brings the gun up, and as it reloads.)
static void RlShellsHide()
{
    void* w = (g_weaponActor && GetTickCount() - g_weaponSeenMs <= 300) ? g_weaponActor : nullptr;
    if (!w || !RlIsLauncher(w) || !RlOffsets() || g_rlo.hidOff < 0) return;
    for (int i = 0; i < 5; ++i) {
        if (g_rlo.shell[i] < 0) continue;
        void* s = *(void**)((uint8_t*)w + g_rlo.shell[i]);
        if (!s || !UE2_IsLive(s)) continue;
        uint32_t* h = (uint32_t*)((uint8_t*)s + g_rlo.hidOff);
        if (!(*h & g_rlo.hidMask)) *h |= g_rlo.hidMask;
    }
}
// Which cell the gun in your hand takes: 0 blaster, 1 sniper, -1 none (anything else reloads the game's way).
static int CellKind()
{
    if (!g_cfg.physicalReload || g_calib || g_scriptedNow || !Motion_Active() || VR_InScreenMode()) return -1;
    if (!g_weaponActor || GetTickCount() - g_weaponSeenMs > 300 || strncmp(g_weaponName, "3P.", 3) != 0) return -1;
    if (g_ctrlState[0] && !strstr(g_ctrlState, "Walking")) return -1;      // turret, panel, down: the game's way
    if (OffRC() < 0) return -1;
    WeaponCfg* w = GetWeaponCfg(g_weaponName);
    int ex = w->haveBox ? ExactGrip(w) : -1;
    if (ex < 0) return -1;
    if (ex == 0 && !w->socket) {                     // the DC-17m (the rocket launcher is held in the same rifle grip -
        if (strstr(g_weaponName, "DC17mBlaster")) return 0;   //  grip 0 too - but in the socket frame: it's one of those below)
        if (strstr(g_weaponName, "DC17mSniper")) return 1;
        if (strstr(g_weaponName, "DC17mAntiArmor")) return 2;
        return -1;
    }
    if (!w->socket) return -1;                       // the Trandoshan guns: held in the commando's own grip, socket frame
    if (strstr(g_weaponName, "Bowcaster") && !RCVR_BcCutOK()) return -1;   // (its bar can't be drawn apart: the game's own reload)
    if (strstr(g_weaponName, "RocketLauncher") && !RCVR_RlCutOK()) return -1;   // (nor the rocket launcher's drum)
    for (int i = 0; i < kNumTrMags; ++i) if (strstr(g_weaponName, kTrMags[i].gun)) return 3 + i;
    return -1;
}
static CellRec* CurCell()
{
    int kind = CellKind();
    if (kind < 0) return nullptr;
    double now = NowSec();
    for (int i = 0; i < g_numCells; ++i) {
        CellRec& r = g_cells[i];
        if (r.weapon != g_weaponActor) continue;
        if (r.kind != kind || strcmp(r.name, g_weaponName) != 0) { r.weapon = nullptr; break; }   // a new weapon at a freed one's address
        r.usedT = now;
        return &r;
    }
    // a free slot, or the one used longest ago (weapons you swap away are spawned anew when you pick them up again)
    int slot = -1;
    for (int i = 0; i < g_numCells && slot < 0; ++i) if (!g_cells[i].weapon) slot = i;
    if (slot < 0 && g_numCells < 6) slot = g_numCells++;
    if (slot < 0) { slot = 0; for (int i = 1; i < g_numCells; ++i) if (g_cells[i].usedT < g_cells[slot].usedT) slot = i; }
    CellRec* c = &g_cells[slot];
    memset(c, 0, sizeof(*c));
    c->weapon = g_weaponActor; c->kind = kind; c->seatT = -10.0; c->usedT = now;
    snprintf(c->name, sizeof(c->name), "%s", g_weaponName);
    return c;
}
static int AmmoTotal(void* weapon)
{
    if (!weapon || IsBadReadPtr((uint8_t*)weapon + kOffAmmoType, 4)) return -1;
    void* a = *(void**)((uint8_t*)weapon + kOffAmmoType);
    if (!ObjIs(a, "Ammo")) return -1;
    int n = *(int*)((uint8_t*)a + kOffAmmoAmount);
    return n < 0 ? 0 : n;
}
static bool AmmoSet(void* weapon, int n)              // (all you carry for it: Ammunition.AmmoAmount)
{
    if (n < 0 || !weapon || IsBadReadPtr((uint8_t*)weapon + kOffAmmoType, 4)) return false;
    void* a = *(void**)((uint8_t*)weapon + kOffAmmoType);
    if (!ObjIs(a, "Ammo") || IsBadWritePtr((uint8_t*)a + kOffAmmoAmount, 4)) return false;
    *(int*)((uint8_t*)a + kOffAmmoAmount) = n;
    return true;
}
// The rockets in a rocket drum taken from your chest: a full drum, or what you have left besides the drum in the gun
// (from the rocket launcher you used last).
static int RlHandRockets()
{
    const CellRec* best = nullptr;
    for (int i = 0; i < g_numCells; ++i) {
        const CellRec& r = g_cells[i];
        if (r.weapon && r.init && IsRlDrum(r.kind) && (!best || r.usedT > best->usedT)) best = &r;
    }
    if (!best || !UE2_IsLive(best->weapon)) return 5;
    int total = AmmoTotal(best->weapon), clip = best->clip > 0 && best->clip <= 5 ? best->clip : 5;
    int r = total < 0 ? clip : total - (best->in ? best->rounds : 0);
    return r < 0 ? 0 : r > clip ? clip : r;
}
static bool Reload_Manages() { CellRec* c = CurCell(); return c && c->init; }
static bool Reload_CanFire()
{
    CellRec* c = CurCell();
    if (!c || !c->init) return true;
    if (IsSmgClip(c->kind) && c->latch > 1.0f) return false;          // the SMG: its latch open, it doesn't fire
    if (IsSgShell(c->kind))                                            // the shotgun: pumped, shut, its slide forward
        return c->chambered && c->rounds > 0 && c->roll < 0.5f && c->rollDur <= 0.0f && c->pump < 0.1f * kSgStroke && !g_sgTrigWait;
    if (IsCcCell(c->kind))                                             // the concussion rifle: shut on a cell
        return c->in && c->rounds > 0 && c->roll < 0.5f && c->rollDur <= 0.0f;
    if (IsBcShell(c->kind) || IsRlDrum(c->kind))                       // the bowcaster: its bar in (not on its way out); the
        return c->in && c->rounds > 0 && c->popAt <= 0.0;              // rocket launcher: its drum
    if (c->kind == 0 && g_cfg.blasterChargingHandle && RCVR_BlHandleCutOK() && !BareCoreDrawn() && c->boltLocked)
        return false;                                                  // DC-17m blaster: charging handle locked forward
    return c->in && c->rounds > 0;
}
static bool Reload_HoldsCell() { return g_hcState != HC_NONE; }
static bool Reload_HoldsRound() { return g_hcState != HC_NONE && IsRound(g_hcKind); }
static bool Reload_HandBusy() { return g_hcState != HC_NONE || NowSec() - g_hcFreeT < 0.6; }
static void Reload_Dry()
{
    static double last = 0; double now = NowSec();
    if (now - last < 0.12) return;
    last = now;
    Snd(g_cfg.sndDry);
    Buzz(1, 1400, 0.012);
}
static bool Reload_GunBar(bool& show, float& fill)
{
    CellRec* c = CurCell();
    if (!c || !c->init) return false;
    show = c->in;
    fill = c->clip > 0 ? (float)c->rounds / (float)c->clip : 1.0f;
    if (fill > 1.0f) fill = 1.0f;
    float t = (float)((NowSec() - c->seatT) / 0.35);  // powering up: the bar sweeps up to the charge
    if (IsCell(c->kind) && t >= 0.0f && t < 1.0f) fill *= t * (2.0f - t);
    return true;
}

// Every game tick: shots fired since last time come off your cell; the game's clip count is set to the cell.
static void Reload_GameTick()
{
    static unsigned tick = 0;
    ++tick;
    CellRec* c = CurCell();
    if (!c || IsBadReadPtr((uint8_t*)c->weapon + OffRC(), 4)) return;
    bool lastTick = c->tickSeen + 1 == tick;            // (this record was kept in step on the game tick before this one)
    c->tickSeen = tick;
    if (!lastTick) c->lockWas = false;
    int total = AmmoTotal(c->weapon);
    if (total < 0) return;
    int* rc = (int*)((uint8_t*)c->weapon + OffRC());
    int cur = *rc;
    if (c->clip <= 0) {
        int d = UE2_DefaultInt(c->weapon, OffRC(), OffAmmoName());
        int want = c->kind == 0 ? g_cfg.cellBlaster : c->kind == 1 ? g_cfg.cellSniper : 0;   // CellSizeBlaster / CellSizeSniper
        if (want > 0 && want < 1000) c->clip = want;
        else c->clip = (d > 0 && d < 1000) ? d : (cur > 0 ? cur : 1);
        Log("Physical reload: '%s' - a full %s is %d shots (%s; the game's class default says %d)", g_weaponName,
            IsRound(c->kind) ? "launcher" : IsSgShell(c->kind) ? "shotgun" : ItemName(c->kind), c->clip,
            (want > 0 && want < 1000) ? "rcvr.ini" : (d > 0 && d < 1000) ? "the weapon's own clip size" : "guessed from the clip it holds now", d);
    }
    if (!c->init) {
        c->init = true; c->in = true; c->rounds = cur > 0 ? cur : 0; c->lastWritten = cur;
        if (c->rounds > c->clip) c->rounds = c->clip;          // a save made while RCVR kept the count one ahead
        if (IsRound(c->kind) && c->rounds <= 0) c->in = false; // a fired round leaves the tube empty
        if (IsSgShell(c->kind)) c->chambered = c->rounds > 0;  // the shotgun: one in its chamber, ready
        if (c->kind == 0 && c->rounds <= 0 && g_cfg.blasterChargingHandle && RCVR_BlHandleCutOK()) {
            c->boltLocked = true; c->boltPos = 8.0f;
        }
        Log("Physical reload: '%s' has %d shots loaded, %d in all", g_weaponName, c->rounds, total);
    }
    bool rlLock = IsRlDrum(c->kind) && RlSecondLock(c->weapon);   // (the rocket launcher's second lock-on)
    if (cur < c->lastWritten) {
        if (IsSgShell(c->kind)) { c->chambered = false; c->spent = true; c->shotMs = GetTickCount(); }   // the shotgun: a spent case
                                                                                                    // in it, to be pumped out
        if (IsRlDrum(c->kind)) {                                   // the rocket launcher:
            if (rlLock) c->salvoT = NowSec();                      // its salvo let go - its rockets leave ~0.4 s on (RlSalvoPending)
            else if (c->lockWas && lastTick && cur == 0) {         // ...they've gone. The game's FireWeapon takes each one twice
                int rest = c->prevTotal - (c->lastWritten + 1);    //  over (each DoFire takes its own, then it takes the clip count
                int give = c->lastWritten < rest ? c->lastWritten : rest;   //  again - as far as there's any left): what it took
                if (give > 0 && c->prevTotal - total > c->lastWritten + 1 && AmmoSet(c->weapon, total + give)) {   //  beyond the drum's
                    static int logs = 0;                                                                         //  rockets goes back
                    if (logs++ < 6) Log("Physical reload: rocket launcher salvo of %d - the %d more the game took from your reserve given back",
                                        c->lastWritten + 1, give);
                    total += give;
                }
            }
            if (c->in && c->rounds > 0) {                          // its rockets turn round to the next
                int fired = c->lastWritten - cur;
                RlSpin(c, fired > c->rounds ? c->rounds : fired);
            }
        }
        if (c->in && c->rounds > 0) {
            c->rounds -= c->lastWritten - cur;
            if (c->rounds <= 0) {                        // ran dry: a double tick in the gun hand
                c->rounds = 0;
                Buzz(1, 2600, 0.02); BuzzLater(1, 0.08, 2600, 0.02);
                static int logs = 0;
                if (IsRound(c->kind)) {                  // the round left with the shot: the tube is empty
                    c->in = false;
                    if (logs++ < 8) Log("Physical reload: anti-armour round fired - a new one is on your chest");
                } else if (IsSgShell(c->kind)) {
                    if (logs++ < 8) Log("Physical reload: shotgun empty - B rolls it open, its shells are on your chest");
                } else if (IsCcCell(c->kind)) {
                    if (logs++ < 8) Log("Physical reload: concussion cell spent - B breaks the gun open, new cells are on your chest");
                } else if (IsRlDrum(c->kind)) {
                    if (logs++ < 8) Log("Physical reload: rocket drum empty - B lets it go, a full one is on your chest");
                } else {
                    if (c->kind == 0 && g_cfg.blasterChargingHandle && RCVR_BlHandleCutOK()) {
                        c->boltLocked = true;
                        c->boltPos = 8.0f;
                        Snd(g_cfg.sndAttachRelease);
                        Log("Physical reload: DC-17m blaster empty - charging handle locked forward (insert fresh cell and pull handle back with grip)");
                    } else if (logs++ < 8) {
                        Log("Physical reload: %s empty - B ejects it, a new one is on your chest", ItemName(c->kind));
                    }
                }
            }
        }
    } else if (cur > c->lastWritten) {
        // the game filled the clip itself (its own reload): that's the cell now
        c->in = true; c->rounds = cur;
        c->boltLocked = false; c->boltPos = 0.0f;
        if (IsSgShell(c->kind)) c->chambered = cur > 0;
        if (cur > c->clip && (c->kind == 0 ? g_cfg.cellBlaster : c->kind == 1 ? g_cfg.cellSniper : 0) <= 0) c->clip = cur;
        static int logs = 0; if (logs++ < 5) Log("Physical reload: the game reloaded '%s' itself (%d shots)", g_weaponName, cur);
    }
    if (c->rounds > total) c->rounds = total;
    if (IsSgShell(c->kind) && c->rounds <= 0) c->chambered = false;
    // one ahead of the cell, so the game never sees 0: its auto-fire checks for a reload straight after the
    // shot that empties the clip, before RCVR gets a look in. The trigger is what stops at an empty cell.
    int want = (c->in ? c->rounds : 0) + 1;
    if (IsBcShell(c->kind) && c->in && c->rounds == 2) want = 2;   // (the bowcaster's charged shot takes 3: not from a bar with
                                                                   //  2 in it - nor does the game see 0 after one shot from it)
    if (IsRlDrum(c->kind) && want > c->clip) want = c->clip;      // (the rocket launcher: never more than its drum holds. Its
                                                                   //  salvo looses the count and one more, and a sixth has no
                                                                   //  tube to leave from: the game fires it from the world's
                                                                   //  origin, which goes off in your face - should the salvo
                                                                   //  catch a count RCVR has left behind, or come before RCVR
                                                                   //  has seen its lock-on. Full, it's 5: one shot leaves 4)
    if (rlLock) {                       // the rocket launcher's second lock-on looses the clip count and one more: while it's
        int d = c->in ? c->rounds : 0;  // on, the count is the drum's own - 0 only while its salvo is on its way, its last rocket
        if (d > 0 || RlSalvoPending(c)) want = d;   // still to leave (a salvo cut short leaves the lock-on set: 0 then would
    }                                   // have the game reload by itself)
    if (want != cur) *rc = want;
    c->lastWritten = want;
    c->lockWas = rlLock; c->prevTotal = total;
}

// ---- poses
static V3 CellPoint(V3 O, V3 F, V3 R, V3 U, float k, float x, float y, float z) { return add(O, mul(add(add(mul(F, x), mul(R, -y)), mul(U, z)), k)); }
// The cell seated in the gun (the gun's axes, origin at the Clip bone) - or the round seated in the launcher
// tube (origin at the round's centre, F = its nose, a degree below the barrel) - or a shotgun shell at the window's
// loading end, with the barrel assembly as it's rolled (SgSeatPose).
static bool SgSeatPose(V3& O, V3& F, V3& R, V3& U, float& k);
static bool CcSeatPose(V3& O, V3& F, V3& R, V3& U, float& k);
static bool SeatPose(int kind, V3& O, V3& F, V3& R, V3& U, float& k)
{
    if (IsSgShell(kind)) return SgSeatPose(O, F, R, U, k);
    if (IsCcCell(kind)) return CcSeatPose(O, F, R, U, k);
    WeaponCfg* w = GetWeaponCfg(g_weaponName);
    V3 gO;
    if (!GunWorld(w, F, R, U, gO)) return false;
    k = w->scale * g_gameDS;
    if (IsRound(kind)) {
        O = CellPoint(gO, F, R, U, k, kRoundSeat[0], kRoundSeat[1], kRoundSeat[2]);
        F = norm(add(mul(F, 0.99985f), mul(U, kRoundDip)));
        R = norm(sub(R, mul(F, dot(R, F))));
        U = cross(F, R);
    } else if (const TrMag* t = TrMagOf(kind)) {
        // the magazine bone in the socket frame (point = s * model point + t; the fit's offset is in the engine's
        // axes, whose y is the exported y mirrored), then the magazine itself is drawn at the model's scale
        float s = w->socket ? w->sockS : 1.0f;
        float tx = w->socket ? w->sockT[0] : 0.0f, ty = w->socket ? -w->sockT[1] : 0.0f, tz = w->socket ? w->sockT[2] : 0.0f;
        O = CellPoint(gO, F, R, U, k, s * t->seat[0] + tx, s * t->seat[1] + ty, s * t->seat[2] + tz);
        k *= s;
    } else O = CellPoint(gO, F, R, U, k, kCellBone[0], kCellBone[1], kCellBone[2]);
    return k > 0.0f;
}
// The cell in the free hand: gripped like the controller's handle, its feed end out past your index finger.
static bool HandCellPose(int kind, float k, V3& O, V3& F, V3& R, V3& U)
{
    Hand& h = g_hand[0];
    if (!h.grip.valid || !h.aim.valid) return false;
    bool left = !g_cfg.leftHanded;
    V3 hF = ToWorldDir(h.aim.F), hR = ToWorldDir(h.aim.R), hU = ToWorldDir(h.aim.U);
    {   // the glove's trims, as the hand is drawn
        float sgn = left ? -1.0f : 1.0f;
        if (g_cfg.handPitch) { hF = RotAxis(hF, hR, g_cfg.handPitch * kDeg); hU = RotAxis(hU, hR, g_cfg.handPitch * kDeg); }
        if (g_cfg.handYaw)   { hF = RotAxis(hF, hU, sgn * g_cfg.handYaw * kDeg); hR = RotAxis(hR, hU, sgn * g_cfg.handYaw * kDeg); }
        if (g_cfg.handRoll)  { hR = RotAxis(hR, hF, sgn * g_cfg.handRoll * kDeg); hU = RotAxis(hU, hF, sgn * g_cfg.handRoll * kDeg); }
    }
    float t = g_cfg.magHoldTilt * kDeg;
    R = norm(add(mul(hU, cosf(t)), mul(hF, sinf(t))));      // feed direction (into the gun once inserted)
    F = norm(sub(hF, mul(R, dot(hF, R))));
    U = cross(F, R);
    V3 back = left ? mul(hR, -1.0f) : hR;                   // back of the hand (as the glove is drawn)
    float ws = g_cfg.worldScale;
    V3 hp = ToWorldPos(h.grip.pos);
    hp = add(hp, mul(add(add(mul(hF, g_cfg.handOffsetFwd), mul(back, g_cfg.handOffsetOut)), mul(hU, g_cfg.handOffsetUp)), ws));
    V3 grip = add(hp, mul(add(add(mul(hF, g_cfg.magHoldFwd), mul(back, -g_cfg.magHoldIn)), mul(hU, g_cfg.magHoldUp)), ws * HandDrawScale(0)));
    const float* c = kCellCentre[kind & 1];
    O = sub(grip, mul(add(add(mul(F, c[0]), mul(R, -c[1])), mul(U, c[2])), k));
    return true;
}
// The round in the free hand, held as the commando holds it in the game's reload animation: pinched at the
// fingertips, pointing along the fingers (measured from the animation in the glove's own frame: x toward the
// fingers, y toward the pinky, z the back of the hand - glove mesh units).
static bool HandRoundPose(float k, V3& O, V3& F, V3& R, V3& U)
{
    Hand& h = g_hand[0];
    if (!h.grip.valid || !h.aim.valid) return false;
    bool left = !g_cfg.leftHanded;
    V3 hF = ToWorldDir(h.aim.F), hR = ToWorldDir(h.aim.R), hU = ToWorldDir(h.aim.U);
    {   // the glove's trims, as the hand is drawn
        float sgn = left ? -1.0f : 1.0f;
        if (g_cfg.handPitch) { hF = RotAxis(hF, hR, g_cfg.handPitch * kDeg); hU = RotAxis(hU, hR, g_cfg.handPitch * kDeg); }
        if (g_cfg.handYaw)   { hF = RotAxis(hF, hU, sgn * g_cfg.handYaw * kDeg); hR = RotAxis(hR, hU, sgn * g_cfg.handYaw * kDeg); }
        if (g_cfg.handRoll)  { hR = RotAxis(hR, hF, sgn * g_cfg.handRoll * kDeg); hU = RotAxis(hU, hF, sgn * g_cfg.handRoll * kDeg); }
    }
    V3 back = left ? mul(hR, -1.0f) : hR;                   // back of the hand (as the glove is drawn)
    float ws = g_cfg.worldScale;
    V3 hp = ToWorldPos(h.grip.pos);                         // the glove's origin
    hp = add(hp, mul(add(add(mul(hF, g_cfg.handOffsetFwd), mul(back, g_cfg.handOffsetOut)), mul(hU, g_cfg.handOffsetUp)), ws));
    float ms = ws * g_cfg.handScale * Hands_UnitMetres() * HandDrawScale(0);   // glove mesh units -> world (at the hand's size)
    auto G = [&](float x, float y, float z) { return add(add(mul(hF, x), mul(hU, -y)), mul(back, z)); };
    F = norm(G(0.998f, 0.038f, -0.052f));                   // the nose, along the fingers
    V3 up = G(0.036f, -0.998f, -0.045f);
    U = norm(sub(up, mul(F, dot(up, F))));
    R = cross(U, F);
    O = add(hp, add(mul(G(15.375f, -4.517f, -4.38f), ms), mul(F, g_cfg.roundHoldFwd * ws)));
    (void)k;
    return true;
}
// A Trandoshan magazine in the free hand, where the game's reload animation has it in the commando's hand.
static bool HandTrMagPose(const TrMag* t, V3& O, V3& F, V3& R, V3& U)
{
    Hand& h = g_hand[0];
    if (!h.grip.valid || !h.aim.valid) return false;
    bool left = !g_cfg.leftHanded;
    V3 hF = ToWorldDir(h.aim.F), hR = ToWorldDir(h.aim.R), hU = ToWorldDir(h.aim.U);
    {   // the glove's trims, as the hand is drawn
        float sgn = left ? -1.0f : 1.0f;
        if (g_cfg.handPitch) { hF = RotAxis(hF, hR, g_cfg.handPitch * kDeg); hU = RotAxis(hU, hR, g_cfg.handPitch * kDeg); }
        if (g_cfg.handYaw)   { hF = RotAxis(hF, hU, sgn * g_cfg.handYaw * kDeg); hR = RotAxis(hR, hU, sgn * g_cfg.handYaw * kDeg); }
        if (g_cfg.handRoll)  { hR = RotAxis(hR, hF, sgn * g_cfg.handRoll * kDeg); hU = RotAxis(hU, hF, sgn * g_cfg.handRoll * kDeg); }
    }
    V3 back = left ? mul(hR, -1.0f) : hR;                   // back of the hand (as the glove is drawn)
    float ws = g_cfg.worldScale;
    V3 hp = ToWorldPos(h.grip.pos);                         // the glove's origin
    hp = add(hp, mul(add(add(mul(hF, g_cfg.handOffsetFwd), mul(back, g_cfg.handOffsetOut)), mul(hU, g_cfg.handOffsetUp)), ws));
    float ms = ws * g_cfg.handScale * Hands_UnitMetres() * HandDrawScale(0);   // glove units -> world (at the hand's size)
    auto G = [&](const float* v) { return add(add(mul(hF, v[0]), mul(hU, -v[1])), mul(back, v[2])); };
    F = norm(G(t->hx));
    V3 up = G(t->hz);
    U = norm(sub(up, mul(F, dot(up, F))));
    R = cross(U, F);                                        // (the right hand - left-handed play - holds it mirrored)
    O = add(hp, mul(G(t->hold), ms));
    return true;
}
static bool HandItemPose(int kind, float k, V3& O, V3& F, V3& R, V3& U)
{
    if (const TrMag* t = TrMagOf(kind)) return HandTrMagPose(t, O, F, R, U);
    return IsRound(kind) ? HandRoundPose(k, O, F, R, U) : HandCellPose(kind, k, O, F, R, U);
}
static V3 HandVelWorld(int i) { return g_hand[i].velValid ? mul(ToWorldDir(g_hand[i].vel), g_cfg.worldScale) : v3(0, 0, 0); }

// A cell let go of: it falls (from where it was, with the speed it had) and lies on the floor a while.
static void SpawnLoose(int kind, V3 O, V3 F, V3 R, V3 U, float k, V3 vel, V3 w, float fill)
{
    if (g_numLoose >= 8) { for (int i = 1; i < g_numLoose; ++i) g_loose[i - 1] = g_loose[i]; --g_numLoose; }
    Loose& L = g_loose[g_numLoose++];
    L.kind = kind; L.o = O; L.F = F; L.R = R; L.U = U; L.k = k; L.vel = vel; L.w = w; L.fill = fill;
    L.t0 = NowSec(); L.rest = false; L.sounded = false;
    FVector s = { O.x, O.y, O.z + 4.0f };
    void* a = g_viewActor ? g_viewActor : g_weaponActor;
    L.haveFloor = a && UE2_TraceDown(a, s, 8.0f * g_cfg.worldScale, L.floorZ);
    const char* how = "the floor below it";
    if (!L.haveFloor) {                                      // no trace: the floor you're standing on
        int lo, ro;
        static int offCH = -2;
        if (offCH == -2) { offCH = UE2_PropOffsetIn("Actor", "CollisionHeight"); if (offCH < 0x30 || offCH > 0x1000) offCH = -1; }
        if (g_viewActor && UE2_ActorOffsets(lo, ro) && !IsBadReadPtr((uint8_t*)g_viewActor + lo, 12)) {
            float h = offCH > 0 ? *(float*)((uint8_t*)g_viewActor + offCH) : 0.0f;
            if (!(h > 5.0f && h < 300.0f)) h = 0.9f * g_cfg.worldScale;
            L.floorZ = ((FVector*)((uint8_t*)g_viewActor + lo))->Z - h;
            L.haveFloor = L.floorZ < O.z;
            how = "the floor you stand on";
        }
    }
    static int logs = 0;
    if (logs++ < 6) Log("Physical reload: %s dropped - lands on %s", ItemName(kind), L.haveFloor ? how : "nothing found (it fades out)");
}
static float TrMagLowest(const TrMag* t, const Loose& L)   // world height of a magazine's lowest corner
{
    float lo = 1e30f;
    for (int i = 0; i < 8; ++i) {
        V3 p = CellPoint(L.o, L.F, L.R, L.U, L.k, (i & 1) ? t->hi[0] : t->lo[0], (i & 2) ? t->hi[1] : t->lo[1], (i & 4) ? t->hi[2] : t->lo[2]);
        if (p.z < lo) lo = p.z;
    }
    return lo;
}
static void UpdateLoose(float dt)
{
    if (dt <= 0.0f) return;
    double now = NowSec();
    float ws = g_cfg.worldScale;
    for (int i = 0; i < g_numLoose; ) {
        Loose& L = g_loose[i];
        float age = (float)(now - L.t0);
        if (age > 20.0f || (!L.haveFloor && age > 2.0f)) { for (int j = i + 1; j < g_numLoose; ++j) g_loose[j - 1] = g_loose[j]; --g_numLoose; continue; }
        float restH = (IsRound(L.kind) ? kRoundRadius : 1.6f) * L.k;   // half the cell's thickness / the round's radius
        const TrMag* tm = TrMagOf(L.kind);
        if (!L.rest) {
            L.vel.z -= 9.8f * ws * dt;
            L.o = add(L.o, mul(L.vel, dt));
            float wl = len(L.w);
            if (wl > 1e-3f) { V3 ax = mul(L.w, 1.0f / wl); float a = wl * dt; L.F = RotAxis(L.F, ax, a); L.R = RotAxis(L.R, ax, a); L.U = RotAxis(L.U, ax, a); }
            if (tm) restH = L.o.z - TrMagLowest(tm, L);     // a magazine: its lowest corner on the floor
            if (L.haveFloor && L.o.z < L.floorZ + restH) {
                L.o.z = L.floorZ + restH;
                if (L.vel.z < -0.6f * ws) {                  // bounce
                    if (!L.sounded) { L.sounded = true; Snd(tm ? SndOr(tm->sLand, g_cfg.sndDrop) : g_cfg.sndDrop); }
                    L.vel.z = -L.vel.z * 0.25f; L.vel.x *= 0.5f; L.vel.y *= 0.5f; L.w = mul(L.w, 0.45f);
                } else { L.rest = true; L.vel = v3(0, 0, 0); L.w = v3(0, 0, 0); }
            }
        } else {
            // settle flat on its wide side, then lie there; after a while it sinks out of sight
            // (a cell's wide side is across its U axis, as the SMG's clip's; a Trandoshan box magazine's across its F axis,
            // a shotgun shell's across its R)
            V3 A = (tm && tm->style == 0) ? L.F : (tm && tm->style == 2) ? L.R : L.U;   // (a shotgun shell: on its broad face)
            bool upright = tm && (tm->style == 4 || tm->style == 5);   // (a bowcaster bar: always the right way up - its model is
            V3 up = v3(0, 0, (A.z >= 0.0f || upright) ? 1.0f : -1.0f);   //  open underneath; a rocket drum: on its hoops' feet)
            V3 ax = cross(A, up); float s = len(ax), a = atan2f(s, dot(A, up));
            if (s > 1e-3f) ax = mul(ax, 1.0f / s); else if (a > 1.0f) ax = L.F; else a = 0.0f;   // (upside down: over about its length)
            if (a > 1e-3f) {
                float step = fminf(a, 6.0f * dt);
                L.F = RotAxis(L.F, ax, step); L.R = RotAxis(L.R, ax, step); L.U = RotAxis(L.U, ax, step);
            }
            if (tm && L.haveFloor) L.o.z += L.floorZ - TrMagLowest(tm, L);   // ...resting on its lowest corner
            if (age > 15.0f) { L.floorZ -= 0.04f * ws * dt; L.o.z -= 0.04f * ws * dt; }
        }
        ++i;
    }
}

static bool InPouch(V3 p)
{
    vr::TrackedDevicePose_t hp = VR_Poses()[vr::k_unTrackedDeviceIndex_Hmd];
    if (!hp.bPoseIsValid) return false;
    Pose H = ToPose(hp.mDeviceToAbsoluteTracking);
    V3 rel = sub(p, H.pos);
    V3 fwd = v3(H.F.x, H.F.y, 0.0f);
    if (len(fwd) < 0.3f) fwd = v3(H.U.x, H.U.y, 0.0f);       // looking straight down
    fwd = norm(fwd);
    float f = rel.x * fwd.x + rel.y * fwd.y, hd = sqrtf(rel.x * rel.x + rel.y * rel.y);
    return rel.z < -0.18f && rel.z > -0.90f && hd < 0.42f && f < 0.30f && f > -0.30f;
}
// Where the support hand goes to brace the gun (that squeeze is for bracing, not for a cell).
static bool NearGunFront(V3 p);
// ...on a gun with a handle for that hand (shotgun, heavy repeater), only within the 15 cm of its handle that
// UpdateTwoHand takes - anywhere else a squeeze there is free for a cell.
static bool BraceSqueezeAt(V3 p)
{
    Hand& rh = g_hand[1];
    WeaponCfg* cw = HeldCfg(); V3 hv;
    if (g_cfg.twoHanded && rh.aim.valid && cw && LeftHandleVec(cw, hv)) {
        V3 H = add(rh.grip.pos, add(add(mul(rh.aim.F, hv.x), mul(rh.aim.R, hv.y)), mul(rh.aim.U, hv.z)));
        return len(sub(p, H)) < 0.15f;
    }
    return NearGunFront(p);
}
static bool NearGunFront(V3 p)
{
    Hand& rh = g_hand[1];
    V3 F, R, U;                                      // (along the gun's barrel as your gun hand holds it)
    if (!rh.aim.valid || !GunFrameAxes(DrawnCfg(), 1, false, F, R, U)) return false;
    V3 rel = sub(p, rh.grip.pos);
    float along = dot(rel, F);
    float perp = len(sub(rel, mul(F, along)));
    return g_cfg.twoHanded && along > 0.05f && along < 0.72f && perp < 0.17f + 0.10f * along;   // UpdateTwoHand's cone, a bit wider
}

static void DropHandCell()
{
    if (g_hcState == HC_NONE) return;
    if (IsSgShell(g_hcKind)) { g_hcState = HC_NONE; g_hcFreeT = NowSec(); return; }   // (a shotgun shell goes back in your pouch)
    float fill = IsRlDrum(g_hcKind) ? (float)RlHandRockets() / 5.0f : 1.0f;            // (a rocket drum: the rockets it held)
    if (g_hcK > 0.0f) SpawnLoose(g_hcKind, g_hcO, g_hcF, g_hcR, g_hcU, g_hcK, HandVelWorld(0), v3(0.0f, 0.0f, 2.0f), fill);
    g_hcState = HC_NONE; g_hcFreeT = NowSec();
}
// The bowcaster's bar twisted `deg` about its length (through its middle) in its channel - its bone's pose.
static void BcTwistPose(V3& O, V3 F, V3& R, V3& U, float k, float deg)
{
    V3 M = CellPoint(O, F, R, U, k, kBcShellMid[0], kBcShellMid[1], kBcShellMid[2]);
    R = RotAxis(R, F, deg * kDeg); U = RotAxis(U, F, deg * kDeg);
    O = sub(M, mul(add(add(mul(F, kBcShellMid[0]), mul(R, -kBcShellMid[1])), mul(U, kBcShellMid[2])), k));
}
static void Eject(CellRec* c)
{
    V3 O, F, R, U; float k;
    if (!SeatPose(c->kind, O, F, R, U, k)) return;
    float ws = g_cfg.worldScale;
    if (IsRound(c->kind)) {
        // the live round slides out of the back of the tube and drops, tumbling end over end
        V3 back = mul(F, -1.0f);
        V3 vel = add(add(add(HandVelWorld(1), mul(back, 1.0f * ws)), mul(U, -0.10f * ws)), mul(R, -0.35f * ws));
        V3 w = add(mul(R, 6.0f), mul(U, 1.0f));
        O = add(O, mul(back, kRoundStroke * 0.7f * k));
        SpawnLoose(c->kind, O, F, R, U, k, vel, w, 1.0f);
    } else if (IsCcCell(c->kind)) {
        // the concussion rifle broken open: its cell springs back up out of its seat and tumbles off over your free hand
        V3 back = mul(F, -1.0f), side = mul(R, g_cfg.leftHanded ? 1.0f : -1.0f);
        V3 vel = add(add(add(HandVelWorld(1), mul(back, 0.85f * ws)), mul(U, 1.1f * ws)), mul(side, 0.25f * ws));
        V3 w = add(mul(R, 5.5f), mul(U, 1.5f));                  // (end over end)
        O = add(O, mul(back, 2.0f * k));
        SpawnLoose(c->kind, O, F, R, U, k, vel, w, c->clip > 0 ? (float)c->rounds / c->clip : 0.0f);
    } else if (IsSmgClip(c->kind)) {
        // the SMG: its latch up, the clip springs up out of its channel (from where it has slid to) and tumbles off
        // to the side of your free hand
        float shift = SmgShift(c);
        O = CellPoint(O, F, R, U, k, shift, 0.0f, 0.0f);
        V3 side = mul(R, g_cfg.leftHanded ? 1.0f : -1.0f);
        V3 vel = add(add(add(HandVelWorld(1), mul(U, 1.25f * ws)), mul(F, -0.30f * ws)), mul(side, 0.35f * ws));
        V3 w = add(mul(F, 5.0f), mul(R, -2.5f));
        O = add(O, mul(U, 1.5f * k));
        SpawnLoose(c->kind, O, F, R, U, k, vel, w, c->clip > 0 ? (float)c->rounds / c->clip : 0.0f);
    } else if (IsBcShell(c->kind)) {
        // the bowcaster: its bar, twisted in its channel, springs up out of it and flies off away from your free hand,
        // rolling over as it goes
        V3 gR = R, gU = U;                                   // (the gun's own side and up)
        BcTwistPose(O, F, R, U, k, kBcTwist);
        V3 side = mul(gR, g_cfg.leftHanded ? -1.0f : 1.0f);
        V3 vel = add(add(add(HandVelWorld(1), mul(gU, 1.7f * ws)), mul(side, 0.8f * ws)), mul(F, 0.1f * ws));
        V3 w = add(mul(F, 7.0f), mul(gU, 1.5f));
        O = add(O, mul(gU, 1.0f * k));
        SpawnLoose(c->kind, O, F, R, U, k, vel, w, c->clip > 0 ? (float)c->rounds / c->clip : 0.0f);
    } else if (IsRlDrum(c->kind)) {
        // the rocket launcher: its catch let go, the drum has slid forward off its axle - it comes away, tumbling forward
        // and down as it goes
        O = add(O, mul(F, kRlSlide * k));
        V3 vel = add(add(HandVelWorld(1), mul(F, 0.9f * ws)), mul(U, 0.45f * ws));
        V3 w = add(mul(R, 3.0f), mul(F, 0.6f));                 // (its front dipping)
        SpawnLoose(c->kind, O, F, R, U, k, vel, w, c->clip > 0 ? (float)c->rounds / c->clip : 0.0f);
    } else if (TrMagOf(c->kind)) {
        // the magazine drops out of the bottom of the gun, the belt pulling out of the receiver after it
        V3 down = mul(U, -1.0f);
        V3 vel = add(add(HandVelWorld(1), mul(down, 0.8f * ws)), mul(F, -0.08f * ws));
        V3 w = add(mul(R, 2.2f), mul(F, 0.9f));
        O = add(O, mul(down, 2.0f * k));
        SpawnLoose(c->kind, O, F, R, U, k, vel, w, c->clip > 0 ? (float)c->rounds / c->clip : 0.0f);
    } else {
        V3 out = mul(R, -1.0f);                              // out of the left side of the gun
        V3 vel = add(add(HandVelWorld(1), mul(out, 1.1f * ws)), mul(U, -0.15f * ws));
        V3 w = add(mul(F, 4.0f), mul(U, 1.5f));              // tumbles as it falls
        O = add(O, mul(out, 1.5f * k));                      // already sliding out
        SpawnLoose(c->kind, O, F, R, U, k, vel, w, c->clip > 0 ? (float)c->rounds / c->clip : 0.0f);
    }
    c->in = false;
    if (IsSmgClip(c->kind)) {                                 // (its sound is part of the latch's: Smg_B)
        Buzz(1, 3200, 0.025); BuzzLater(1, 0.04, 1600, 0.02); Buzz(0, 900, 0.01);
    } else if (IsCcCell(c->kind)) {                           // (its seat letting it go)
        CcSound(kCcSndPop, true);
        Buzz(1, 3999, 0.025); BuzzLater(1, 0.05, 1800, 0.02);
    } else if (IsBcShell(c->kind)) {                          // (its sound: Bc_B's - the catch, the twist, the spring)
        Buzz(1, 3999, 0.025); BuzzLater(1, 0.05, 1800, 0.02);
    } else if (IsRlDrum(c->kind)) {                           // (its sounds: Rl_B's - the catch, the rattle) the gun's front
        Buzz(1, 3999, 0.03); BuzzLater(1, 0.06, 1500, 0.04);   //  much lighter in your hand
    } else if (const TrMag* t = TrMagOf(c->kind)) {          // heavier: the release clunk, the gun lighter in your hand
        Snd(SndOr(t->sEject, g_cfg.sndEject));
        Buzz(1, 3999, 0.03); BuzzLater(1, 0.05, 2200, 0.03);
    } else {
        Snd(g_cfg.sndEject);
        Buzz(1, 3999, 0.022); BuzzLater(1, 0.035, 1500, 0.02);
    }
    static int logs = 0;
    if (logs++ < 6) Log("Physical reload: %s ejected (%d shots back in your reserve)", ItemName(c->kind), c->rounds);
}
static void Seat(CellRec* c)
{
    int total = AmmoTotal(c->weapon);
    c->in = true;
    c->rounds = total < 0 ? c->clip : (total < c->clip ? total : c->clip);
    c->seatT = NowSec();
    g_hcState = HC_NONE; g_hcFreeT = NowSec(); g_braceBlock = true;
    if (IsRound(c->kind)) {                                  // a heavy clack, then the launcher arms: a low rumble
        Snd(g_cfg.sndRoundSeat);
        Buzz(0, 3999, 0.06); Buzz(1, 3999, 0.05); BuzzLater(1, 0.12, 1800, 0.10);
    } else if (IsSmgClip(c->kind)) {                          // down in its channel: a solid click in both hands
        SmgSound(kSmgSndIn, TrMagOf(c->kind)->sSeat);
        Buzz(0, 3999, 0.05); Buzz(1, 3999, 0.045); BuzzLater(0, 0.07, 1500, 0.02);
    } else if (IsCcCell(c->kind)) {                           // home in its seat: a heavy clunk
        CcSound(kCcSndSeat, true);
        Buzz(0, 3999, 0.06); Buzz(1, 3999, 0.05); BuzzLater(1, 0.09, 1600, 0.04);
    } else if (IsBcShell(c->kind)) {                          // pressed home in its channel: a clack in both hands
        BcSound(kBcSndSeat, true);
        Buzz(0, 3999, 0.05); Buzz(1, 3999, 0.05); BuzzLater(1, 0.08, 1700, 0.03);
    } else if (IsRlDrum(c->kind)) {                           // slid home on its axle, its catch snapping shut: a heavy clack,
        Snd(SndOr(TrMagOf(c->kind)->sSeat, g_cfg.sndSeat));   //  then the catch
        c->spinFrom = 0.0f; c->spinT0 = 0.0; c->spinClick = false;
        Buzz(0, 3999, 0.06); Buzz(1, 3999, 0.06); BuzzLater(1, 0.07, 3999, 0.03); BuzzLater(1, 0.14, 1800, 0.04);
    } else if (const TrMag* t = TrMagOf(c->kind)) {          // slammed home: a hard knock in both hands, the belt settling
        Snd(SndOr(t->sSeat, g_cfg.sndSeat));
        Buzz(0, 3999, 0.07); Buzz(1, 3999, 0.06); BuzzLater(1, 0.10, 2000, 0.05); BuzzLater(0, 0.10, 1200, 0.03);
    } else {
        Snd(g_cfg.sndSeat);
        Buzz(0, 3999, 0.05); Buzz(1, 3999, 0.04); BuzzLater(1, 0.10, 2400, 0.03);
    }
    static int logs = 0;
    if (logs++ < 8) Log("Physical reload: %s seated - %d shots%s", ItemName(c->kind), c->rounds,
                        IsSmgClip(c->kind) && c->latch > 1.0f ? " (shut the latch over it and it fires)" :
                        IsCcCell(c->kind) && c->roll > 1.0f ? " (swing the gun shut and it fires)" :
                        (c->kind == 0 && c->boltLocked && g_cfg.blasterChargingHandle && RCVR_BlHandleCutOK())
                            ? " (pull charging handle back with grip to complete reload)" : "");
}

// ---- the Trandoshan SMG: the latch and the clip
// The game's own clip model (its SMG hangs one on its first-person gun, so it's loaded while you carry one): looked up
// in the game tick while an SMG is about (again after a level unloads; while missing, once a second, and loaded from
// its package once), and only read from here when drawing.
static void*    g_smgClipSM = nullptr;
static unsigned g_smgClipGen = 0;
static void* SmgClipMesh() { return (g_smgClipSM && g_smgClipGen == UE2_ObjectsGen()) ? g_smgClipSM : nullptr; }
static void SmgClipMeshRefresh()
{
    static DWORD nextTry = 0; static bool loadTried = false; static int logs = 0;
    if (SmgClipMesh()) return;
    DWORD now = GetTickCount();
    if (g_smgClipGen == UE2_ObjectsGen() && (int)(now - nextTry) < 0) return;
    nextTry = now + 1000;
    g_smgClipSM = UE2_FindStaticMesh("TrandoshanUziClip", loadTried ? nullptr : "weapons.TrandoshanWeapons.TrandoshanUziClip");
    g_smgClipGen = UE2_ObjectsGen();
    loadTried = true;
    if (logs++ < 3) Log("Physical reload: the SMG's clip model %s", g_smgClipSM ? "found" : "NOT found - its clip isn't drawn apart");
}
// The held SMG's own model (for its latch: drawn with its class's skins, g_heldTPDef, as its holster draws it).
static void* SmgGunMesh()
{
    if (!g_weaponName[0]) return nullptr;
    WeaponCfg* w = GetWeaponCfg(g_weaponName);
    return (w->haveBox && w->sm && UE2_IsLive(w->sm)) ? w->sm : nullptr;
}
// The SMG's latch and clip can be drawn apart from it (its own left out of its draw); if not, its latch never opens
// (B simply ejects the clip) and the gun is drawn as its model has it.
static bool SmgCanApart() { return RCVR_SmgCutOK() && SmgClipMesh() && SmgGunMesh(); }
static void SmgSteam();
// An effect class looked up by name for spawning - and again after every clean-up of unused objects (a level change
// frees the old level's effect classes; spawning one through a pointer kept from before crashes the game).
struct ClassRef { void* cls; unsigned gen; bool logged; };
static void* LiveClass(ClassRef& r, const char* path)
{
    unsigned g = UE2_ObjectsGen();
    if (r.gen != g) { r.gen = g; r.cls = UE2_LoadClass(path); }
    return r.cls;
}
static void Smg_GameTick()
{
    CellRec* c = CurCell();
    bool about = (c && IsSmgClip(c->kind)) || (g_hcState != HC_NONE && IsSmgClip(g_hcKind));
    for (int i = 0; i < g_numLoose && !about; ++i) about = IsSmgClip(g_loose[i].kind);
    if (about) SmgClipMeshRefresh();
    if (g_smgSteamReq) { g_smgSteamReq = false; if (c && IsSmgClip(c->kind) && Holster_GunOut()) SmgSteam(); }
}
// Its third-person model's frame in the world: point (exported axes, model units) -> world, and back.
struct SmgFrame { V3 O, F, R, U; float k, s, t[3]; };
static bool SmgGunFrame(SmgFrame& g)
{
    WeaponCfg* w = GetWeaponCfg(g_weaponName);
    if (!GunWorld(w, g.F, g.R, g.U, g.O)) return false;
    g.k = w->scale * g_gameDS;
    g.s = w->socket ? w->sockS : 1.0f;
    g.t[0] = w->socket ? w->sockT[0] : 0.0f; g.t[1] = w->socket ? -w->sockT[1] : 0.0f; g.t[2] = w->socket ? w->sockT[2] : 0.0f;
    return g.k > 0.0f && g.s > 0.0f;
}
static V3 SmgPt(const SmgFrame& g, float x, float y, float z)
{
    return CellPoint(g.O, g.F, g.R, g.U, g.k, g.s * x + g.t[0], g.s * y + g.t[1], g.s * z + g.t[2]);
}
static V3 SmgLocal(const SmgFrame& g, V3 P)                     // world -> model (exported axes)
{
    V3 d = sub(P, g.O);
    return v3((dot(d, g.F) / g.k - g.t[0]) / g.s, (-dot(d, g.R) / g.k - g.t[1]) / g.s, (dot(d, g.U) / g.k - g.t[2]) / g.s);
}
// The latch swung up `deg` about its hinge: the model's axes (world) and origin for drawing it there.
static void SmgLatchPose(const SmgFrame& g, float deg, V3& O, V3& X, V3& Z)
{
    float a = deg * kDeg, c = cosf(a), sn = sinf(a);
    X = norm(sub(mul(g.F, c), mul(g.U, sn)));                    // (in the model: x -> (cos, 0, -sin), z -> (sin, 0, cos))
    Z = norm(add(mul(g.F, sn), mul(g.U, c)));
    V3 H = SmgPt(g, kSmgHinge[0], kSmgHinge[1], kSmgHinge[2]);
    float kk = g.k * g.s;
    O = sub(H, mul(add(add(mul(X, kSmgHinge[0]), mul(g.R, -kSmgHinge[1])), mul(Z, kSmgHinge[2])), kk));
}
static void SmgLatchMove(CellRec* c, float to, float dur, bool sound)
{
    c->latchFrom = c->latch; c->latchTo = to; c->latchDur = dur; c->latchT0 = NowSec(); c->shutSound = sound; c->latchPush = false;
}
static void SmgLatchShut(CellRec* c)
{
    c->latch = 0.0f; c->latchDur = 0.0f; c->latchPush = false;
    SmgSound(kSmgSndShut, g_cfg.sndAttachLock);
    Buzz(0, 3999, 0.05); Buzz(1, 3999, 0.05); BuzzLater(1, 0.08, 1800, 0.03);
    static int logs = 0;
    if (logs++ < 8) Log("Physical reload: SMG latch shut%s", c->in ? (c->rounds > 0 ? " - ready to fire" : " - but the clip in it is empty") : " - no clip in it");
}
// The game's own hydraulic steam, out of both sides as the latch comes up (AnimNotify_Effect in its reload) - spawned
// from the game tick (Smg_GameTick), as the game's own spawns are.
static void SmgSteam()
{
    static ClassRef ref = { nullptr, 0, false };
    void* cls = LiveClass(ref, "CTEffects.TRAN_SMG_HydraulicSteam");
    if (!ref.logged) { ref.logged = true; Log("Physical reload: SMG hydraulic steam %s", cls ? "found" : "NOT found (no steam)"); }
    SmgFrame g;
    if (!cls || !g_viewActor || !SmgGunFrame(g)) return;
    for (int i = 0; i < 2; ++i) {
        V3 P = SmgPt(g, kSmgSteam[i][0], kSmgSteam[i][1], kSmgSteam[i][2]);
        V3 d = i == 0 ? g.R : mul(g.R, -1.0f);
        FVector loc = { P.x, P.y, P.z };
        void* e = UE2_Spawn(g_viewActor, cls, loc, RotFromAxes(d, g.U));
        static int logs = 0;
        if (logs++ < 2) Log("Physical reload: SMG steam %s", e ? "spawned" : "NOT spawned");
    }
}
// Every frame with the SMG in your hand: the latch swinging, the clip springing out, the steam.
static void Smg_Tick(CellRec* c, double now)
{
    if (c->latchDur > 0.0f) {
        float t = (float)((now - c->latchT0) / c->latchDur);
        if (t >= 1.0f) {
            c->latch = c->latchTo; c->latchDur = 0.0f;
            if (c->latchTo <= 0.0f) { if (c->shutSound) SmgLatchShut(c); else c->latch = 0.0f; }
            else Buzz(1, 1400, 0.012);
        } else if (t > 0.0f) {
            float e = 1.0f - (1.0f - t) * (1.0f - t);            // fast, then settling (a sprung hydraulic latch)
            c->latch = c->latchFrom + (c->latchTo - c->latchFrom) * e;
        }
    }
    if (!Holster_GunOut()) { c->steamAt = 0.0; return; }        // (the gun on your body: the clip springs out once it's back)
    static double cantSince = 0.0;                              // (a latch that can't be shown open is shut - after a moment,
    if (SmgCanApart()) cantSince = 0.0;                         //  as freed objects drop the clip model until the next tick)
    else if (cantSince <= 0.0) cantSince = now;
    if (cantSince > 0.0 && now - cantSince > 0.5 && c->latch > 0.0f && c->latchDur <= 0.0f) { c->latch = 0.0f; c->latchPush = false; }
    if (c->steamAt > 0.0 && now >= c->steamAt) { if (now - c->steamAt < 0.3) g_smgSteamReq = true; c->steamAt = 0.0; }   // (not late)
    if (c->popAt > 0.0 && now >= c->popAt && c->latchDur <= 0.0f) { c->popAt = 0.0; if (c->in && c->latch > 30.0f) Eject(c); }
}
// B: shut (or partly), it swings open - and a clip in it springs out after; open with a clip in, the clip springs
// out; open and empty, it shuts. (If its latch can't be shown apart, B simply ejects the clip.)
static void Smg_B(CellRec* c, double now)
{
    if (c->popAt > 0.0 || c->latchDur > 0.0f) return;          // (already on its way out / the latch swinging)
    const TrMag* t = TrMagOf(c->kind);
    static int logs = 0;
    if (!SmgCanApart()) {
        if (c->in) { SmgSound(kSmgSndOut, t->sEject); Eject(c); }
        else Buzz(1, 500, 0.012);
        return;
    }
    if (c->latch < 45.0f) {
        bool fromShut = c->latch < 1.0f;
        float dur = 0.02f + 0.14f * (kSmgLatchOpen - c->latch) / kSmgLatchOpen;
        SmgLatchMove(c, kSmgLatchOpen, dur, false); c->latchT0 = now + 0.02;
        if (fromShut) c->steamAt = now + 0.18;                   // (its hydraulics vent as it unlatches)
        Buzz(1, 3999, 0.02); BuzzLater(1, 0.06, 2600, 0.03);   // the latch's catch letting go, then its swing
        if (c->in) {
            c->popAt = fromShut ? now + kSmgPopDelay : now + 0.04 + dur;
            if (fromShut) { float part[2] = { kSmgSndOpen[0], kSmgSndOut[1] }; SmgSound(part, t->sEject); }
            else SmgSound(kSmgSndOut, t->sEject);
        } else SmgSound(kSmgSndOpen, t->sEject);
        if (logs++ < 8) Log("Physical reload: SMG latch opened%s", c->in ? " - the clip springs out" : "");
    } else if (c->in) {
        c->popAt = now;
        SmgSound(kSmgSndOut, t->sEject);
    } else if (g_hcState != HC_ENGAGED) {                         // (not onto a clip half in)
        SmgLatchMove(c, 0.0f, 0.13f, true);
        if (logs++ < 8) Log("Physical reload: SMG latch shut with B (no clip in it)");
    }
}
// Your free hand on the open latch: push it down over the clip and it shuts (it follows your hand as you push it
// - from above or in front, the way it closes); or squeeze your grip on it and it swings shut by itself.
static bool Smg_LatchHand(CellRec* c)                           // true: that squeeze went to the latch
{
    Hand& fh = g_hand[0];
    if (c->latch < 0.5f || c->latchDur > 0.0f || !c->in || !fh.grip.valid || g_twoHanded || Module_Busy() || Grenade_Busy(0) ||
        Scav_HandBusy(0)) {                                      // (over no clip it stays up: B shuts an empty one)
        c->latchPush = false; return false;
    }
    SmgFrame g;
    if (!SmgGunFrame(g)) { c->latchPush = false; return false; }
    V3 q = SmgLocal(g, ToWorldPos(fh.grip.pos));
    float rx = q.x - kSmgHinge[0], ry = q.y - kSmgHinge[1], rz = q.z - kSmgHinge[2];
    float dist = sqrtf(rx * rx + rz * rz);
    float phi = atan2f(rz, -rx) / kDeg;                          // 0 lying back along the gun (shut), 90 straight up
    bool zone = fabsf(ry) < kSmgLatchHalfW + 5.0f && dist > 0.2f * kSmgLatchLen && dist < 1.35f * kSmgLatchLen && phi > -20.0f && phi < 130.0f;
    float dperp = dist * sinf((phi - c->latch) * kDeg);         // + in front of / above the latch: the side you shut it from
    if (zone && eLGrip.pressed && dperp > -4.0f && dperp < 10.0f) {  // a squeeze on it: it swings shut
        SmgLatchMove(c, 0.0f, 0.12f * c->latch / kSmgLatchOpen + 0.04f, true);
        g_braceBlock = true;                                     // (that squeeze isn't a brace,
        g_hcFreeT = NowSec();                                    //  nor a punch)
        Buzz(0, 2000, 0.02);
        return true;
    }
    if (!c->latchPush) {
        if (zone && dperp > -2.0f && dperp < 9.0f) {             // touching it (your grip point is in your fist)
            c->latchPush = true; c->pushOff = phi - c->latch;
            if (c->pushOff < 0.0f) c->pushOff = 0.0f;
            g_hcFreeT = NowSec();
            Buzz(0, 900, 0.012);
        }
        return false;
    }
    if (!zone || phi - c->pushOff > c->latch + 12.0f) { c->latchPush = false; return false; }   // your hand came away from it
    g_hcFreeT = NowSec();                                        // (shoving it down isn't a punch)
    float want = phi - c->pushOff;
    if (want < c->latch) {
        c->latch = want < 0.0f ? 0.0f : want;
        if (c->latch <= 6.0f) SmgLatchShut(c);
    }
    return false;
}
// ---- the Trandoshan shotgun: its pump and its barrel assembly (SmgFrame / SmgGunFrame / SmgPt: the held gun's frame)
// The barrel assembly rolled over `deg`: where the gun's left (L2) and top (U2) have gone (the left side comes up).
static void SgRollAxes(const SmgFrame& g, float deg, V3& L2, V3& U2)
{
    float a = deg * kDeg, c = cosf(a), sn = sinf(a);
    V3 L = mul(g.R, -1.0f);
    L2 = add(mul(L, c), mul(g.U, sn));
    U2 = sub(mul(g.U, c), mul(L, sn));
}
// A point of the barrel assembly (model coords) with it rolled over `deg`, in the world.
static V3 SgPt(const SmgFrame& g, float deg, float x, float y, float z)
{
    V3 L2, U2; SgRollAxes(g, deg, L2, U2);
    V3 H = SmgPt(g, kSgPivot[0], kSgPivot[1], kSgPivot[2]);
    float kk = g.k * g.s;
    return add(H, mul(add(add(mul(g.F, x - kSgPivot[0]), mul(L2, y - kSgPivot[1])), mul(U2, z - kSgPivot[2])), kk));
}
// Its slide and barrel assembly can be drawn apart from the rest of its model (main.cpp filters 14 - 17).
static bool SgCanApart() { return RCVR_SgCutOK() && SmgGunMesh(); }
static bool SgDrawnApart(CellRec* c)
{
    if (!c || !c->init || !IsSgShell(c->kind) || !Holster_GunOut() || !SgCanApart()) return false;
    SmgFrame g;
    return SmgGunFrame(g);
}
// A shell at the window's loading end (shell 8's place), with the barrel assembly as it's rolled: its x out of the
// window, its z the assembly's top (the shell's own axes: TrMag hold), at the model's scale.
static bool SgSeatPose(V3& O, V3& F, V3& R, V3& U, float& k)
{
    CellRec* c = CurCell();
    SmgFrame g;
    if (!c || !IsSgShell(c->kind) || !SmgGunFrame(g)) return false;
    float deg = SgCanApart() ? c->roll : 0.0f;
    V3 L2, U2; SgRollAxes(g, deg, L2, U2);
    V3 p = SgSlot(kSgSlots - 1);
    O = SgPt(g, deg, p.x, p.y, p.z);
    F = L2; R = g.F; U = U2;
    k = g.k * g.s;
    return k > 0.0f;
}
static void SgRollMove(CellRec* c, float to, float dur, bool sound)
{
    c->rollFrom = c->roll; c->rollTo = to; c->rollDur = dur; c->rollT0 = NowSec(); c->lockSound = sound; c->rollPush = false;
}
static void SgLock(CellRec* c)                                   // rolled back down: it locks
{
    c->roll = 0.0f; c->rollDur = 0.0f; c->rollPush = false;
    Snd(SndOr(kSgShut2, g_cfg.sndAttachLock));
    Buzz(0, 3999, 0.05); Buzz(1, 3999, 0.05); BuzzLater(1, 0.08, 1800, 0.03);
    static int logs = 0;
    if (logs++ < 8) Log("Physical reload: shotgun shut%s", c->chambered ? " - ready to fire" : SgTube(c) > 0 ? " - pump it to load a shell" : " - and empty");
}
// The pump's sound: its own recording cut in two (back, forward) through RCVR's audio; if that can't be read, the
// game's whole pump sound once, as it closes.
static int SgAudio()
{
    static int id = -2;
    if (id == -2) id = Audio_Load("fol_GEN_shotgunCock_01");      // (read on a thread: the game's whole sound until then)
    return id;
}
static void SgPumpSound(bool back)
{
    int id = SgAudio();
    const float* part = back ? kSgSndBack : kSgSndFwd;
    if (Audio_Ready(id) && Audio_PlayPart(id, part[0], part[1], g_cfg.sgPumpVolume)) return;
    if (!back) Snd(SndOr(kSgCock, g_cfg.sndSeat));
}
// The game's own wait between shots (Weapon.NextShotTime against LevelInfo.TimeSeconds - its ShotDelay is the length
// of its own pumping animation): where they are in the weapon, false if not found.
static bool SgShotTimes(void* weapon, float** next, float* now)
{
    static int oNext = -2, oLevel = -2, oTime = -2;
    if (oNext == -2) {
        oNext = UE2_PropOffsetIn("Weapon", "NextShotTime"); oLevel = UE2_PropOffsetIn("Actor", "Level"); oTime = UE2_PropOffsetIn("LevelInfo", "TimeSeconds");
        Log("Physical reload: the shotgun's shot delay - Weapon.NextShotTime +0x%X, Actor.Level +0x%X, LevelInfo.TimeSeconds +0x%X", oNext, oLevel, oTime);
    }
    uint8_t* w = (uint8_t*)weapon;
    if (!w || oNext < 0x28 || oLevel < 0x28 || oTime < 0x28 || !UE2_IsLive(w) || IsBadReadPtr(w + oNext, 4) || IsBadReadPtr(w + oLevel, 4)) return false;
    uint8_t* lvl = *(uint8_t**)(w + oLevel);
    if (!lvl || IsBadReadPtr(lvl + oTime, 4)) return false;
    *next = (float*)(w + oNext); *now = *(float*)(lvl + oTime);
    return true;
}
// Pumped: that wait ends now - your pump is the wait.
static void SgReleaseShotDelay(void* weapon)
{
    float* next; float now;
    if (SgShotTimes(weapon, &next, &now) && now == now && *next == *next && *next > now) *next = now;
}
// A light tick in the pump hand as the slide runs (it isn't sounded until it's all the way back or forward), unless a
// stronger buzz is on.
static void SgFeel(float moved)
{
    g_sgFeel += fabsf(moved);
    if (g_sgFeel < 2.2f) return;
    g_sgFeel = 0.0f;
    if (NowSec() >= g_buzzUntil[0] || g_buzzUs[0] <= 450) Buzz(0, 450, 0.006);
}
// Every frame with the shotgun in your hand: its barrel assembly rolling, a spent case landing.
static void Sg_Tick(CellRec* c, double now)
{
    if (c->rollDur > 0.0f) {
        float t = (float)((now - c->rollT0) / c->rollDur);
        if (t >= 1.0f) {
            c->roll = c->rollTo; c->rollDur = 0.0f;
            if (c->rollTo <= 0.0f) { if (c->lockSound) SgLock(c); else c->roll = 0.0f; }
            else Buzz(1, 2200, 0.02);                                // (right over: it stops)
        } else if (t > 0.0f) {
            float e = t * t * (3.0f - 2.0f * t);
            c->roll = c->rollFrom + (c->rollTo - c->rollFrom) * e;
        }
    }
    if (c->landAt > 0.0 && now >= c->landAt) { if (now - c->landAt < 0.3) Snd(kSgCaseLand); c->landAt = 0.0; }   // (not late)
    static double cantSince = 0.0;                                   // (as the SMG's latch: a roll that can't be shown is shut)
    if (SgCanApart()) cantSince = 0.0;
    else if (cantSince <= 0.0) cantSince = now;
    if (cantSince > 0.0 && now - cantSince > 0.5 && c->roll > 0.0f && c->rollDur <= 0.0f) { c->roll = 0.0f; c->rollPush = false; }
}
// B: shut, it rolls over (its window comes up for shells); rolled over, it rolls back and locks.
static void Sg_B(CellRec* c)
{
    static int logs = 0, nlogs = 0;
    const char* why = c->rollDur > 0.0f ? "it's rolling" : g_hcState == HC_ENGAGED ? "a shell is going in" :
                      c->pumpBack ? "its slide is back - push it home first" :     // (a slide only part way back springs home)
                      !SgCanApart() ? "it can't be drawn rolled (shells go in at its side)" : nullptr;
    if (why) {
        Buzz(1, 500, 0.012);
        if (nlogs++ < 6) Log("Physical reload: B on the shotgun - not now, %s", why);
        return;
    }
    if (c->roll < 1.0f) {
        SgRollMove(c, kSgOpen, 0.24f, false);
        Snd(SndOr(TrMagOf(c->kind)->sEject, g_cfg.sndEject));
        Buzz(1, 3999, 0.02); BuzzLater(1, 0.10, 2400, 0.03);
        if (logs++ < 8) Log("Physical reload: shotgun rolled open - %d shell%s in its tube, room for %d", SgTube(c), SgTube(c) == 1 ? "" : "s",
                            c->clip - c->rounds > 0 ? c->clip - c->rounds : 0);
    } else {
        SgRollMove(c, 0.0f, 0.10f + 0.12f * c->roll / kSgOpen, true);
        Snd(SndOr(kSgShut1, g_cfg.sndEject));
        if (logs++ < 8) Log("Physical reload: shotgun rolled shut with B");
    }
}
// Your free hand on the rolled-over handle: push it back down (it follows your hand) and it locks; or squeeze your
// grip on it and it rolls back by itself.
static bool Sg_HandleHand(CellRec* c)                           // true: that squeeze went to the handle
{
    Hand& fh = g_hand[0];
    if (c->roll < 1.0f || c->rollDur > 0.0f || !fh.grip.valid || g_twoHanded || Module_Busy() || Grenade_Busy(0) || Scav_HandBusy(0)) {
        c->rollPush = false; return false;
    }
    SmgFrame g;
    if (!SmgGunFrame(g)) { c->rollPush = false; return false; }
    V3 q = SmgLocal(g, ToWorldPos(fh.grip.pos));                     // the hand in the gun's frame
    float ry = q.y - kSgPivot[1], rz = q.z - kSgPivot[2];
    float dist = sqrtf(ry * ry + rz * rz);
    float phi = atan2f(rz, ry) / kDeg;                              // 0 out to the left (shut), 90 straight up
    bool zone = q.x > kSgHandleX[0] - 5.0f && q.x < kSgHandleX[1] + 5.0f && dist > kSgHandleR[0] - 2.0f && dist < kSgHandleR[1] + 6.0f &&
                phi > -25.0f && phi < 150.0f;
    float dperp = dist * sinf((phi - c->roll) * kDeg);             // + past the handle on the side you shut it from
    bool pouch = InPouch(fh.grip.pos) && c->rounds < c->clip;          // (at your chest with room for shells: that squeeze takes one)
    if (zone && eLGrip.pressed && !pouch && dperp > -6.0f && dperp < 11.0f) {   // a squeeze on it: it rolls back by itself
        SgRollMove(c, 0.0f, 0.06f + 0.14f * c->roll / kSgOpen, true);
        Snd(SndOr(kSgShut1, g_cfg.sndEject));
        g_braceBlock = true;                                        // (that squeeze isn't a brace,
        g_hcFreeT = NowSec();                                       //  nor a punch)
        Buzz(0, 2000, 0.02);
        return true;
    }
    if (!c->rollPush) {
        if (zone && dperp > -2.5f && dperp < 9.0f) {                // touching it (your grip point is in your fist)
            c->rollPush = true; c->rollOff = phi - c->roll;
            if (c->rollOff < 0.0f) c->rollOff = 0.0f;
            g_hcFreeT = NowSec();
            Buzz(0, 900, 0.012);
        }
        return false;
    }
    if (!zone || phi - c->rollOff > c->roll + 15.0f) { c->rollPush = false; return false; }   // your hand came away from it
    g_hcFreeT = NowSec();                                           // (shoving it down isn't a punch)
    float want = phi - c->rollOff;
    if (want < c->roll) {
        float before = c->roll;
        c->roll = want < 0.0f ? 0.0f : want;
        if (before >= 55.0f && c->roll < 55.0f) Snd(SndOr(kSgShut1, g_cfg.sndEject));   // (its roll-back as it goes)
        if (c->roll <= 8.0f) SgLock(c);
    }
    return false;
}
// The pump, every frame: your free hand on it (braced on the gun - or gripping its handle) slides it back and forward
// along the gun. All the way back, the spent case comes out (or a live shell, back to your reserve); all the way forward
// again, a shell from the tube goes into the chamber - and the gun fires. Let go of it once it has been back and it
// springs forward, loading. With a live shell chambered the action is locked (as a pump gun's is until it fires): the
// slide stays put as your hand shifts, and only a firm pull back (~3.6 cm) unlocks it - otherwise it takes ~0.8 cm.
static void Sg_Pump(CellRec* c, double now, float dt)
{
    static double lastRun = 0.0;
    if (now - lastRun > 0.1) g_sgHold = false;                          // (after a pause: a fresh hold, the hand may have moved)
    lastRun = now;
    if (!eRTrig.down) g_sgTrigWait = false;
    WeaponCfg* w = GetWeaponCfg(g_weaponName);
    SmgFrame g;
    Hand& lh = g_hand[0];
    bool can = c->roll < 0.5f && c->rollDur <= 0.0f && Holster_GunOut() && lh.grip.valid && SmgGunFrame(g);
    V3 q = can ? SmgLocal(g, ToWorldPos(lh.grip.pos)) : v3(0.0f, 0.0f, 0.0f);   // the hand in the gun's frame
    bool hold = false;
    if (can && g_twoHanded) hold = true;                                // braced (on its handle - or, left-handed, wherever)
    else if (can && !Reload_HoldsCell() && !Module_Busy() && !Grenade_Busy(0) && !Scav_HandBusy(0)) {
        float hx = 0.5f * (kSgHandleX[0] + kSgHandleX[1]) - c->pump, ry = q.y - kSgPivot[1], rz = q.z - kSgPivot[2];
        bool atHandle = fabsf(q.x - hx) < 9.0f && ry > kSgHandleR[0] - 3.0f && ry < kSgHandleR[1] + 4.0f && fabsf(rz) < 9.0f;
        hold = g_sgHold ? eLGrip.down : (atHandle && eLGrip.pressed);   // (not braced: grip the handle itself)
    }
    float kk = g.k * g.s;
    float was = c->pump;
    float mPer = (can && kk > 0.0f) ? kk / g_cfg.worldScale : 0.0f;    // metres per model unit
    static int tugLogs = 0;
    if (hold && mPer > 0.0f) {
        if (!g_sgHold) {                                                // took hold: the slide stays where it is
            g_sgHoldT = now; g_sgPrevX = q.x; g_sgVel = 0.0f;
            g_sgFree = c->pump > 0.0f; g_sgAnchor = q.x + c->pump;
        }
        float v = dt > 0.0f ? (g_sgPrevX - q.x) * mPer / dt : 0.0f;    // (back = toward the gun hand)
        g_sgPrevX = q.x;
        if (dt > 0.0f) g_sgVel += (v - g_sgVel) * (1.0f - expf(-dt / 0.03f));
        if (!g_sgFree) {                                                // at rest: a tug pulls it free; a slow shift of
            bool locked = c->chambered && !c->spent;                    // the hand just slides on the handle
            const bool shut = locked && g_cfg.sgPumpLock;               // ("Shotgun: lock the pump": not at all till it's
            if (shut) g_sgAnchor = q.x;                                 //  fired, and then it takes a fresh tug)
            const float* tug = locked ? kSgTugLocked : kSgTugFree;
            float d = g_sgAnchor - q.x;                                 // (model units the hand is back of it)
            if (d < 0.0f || now - g_sgHoldT <= kSgSettle) { g_sgAnchor = q.x; d = 0.0f; }   // (settling in: it rests)
            if (!shut && d * mPer >= tug[0] && g_sgVel >= tug[1]) {
                float past = d - tug[0] / mPer;                         // free: it follows the hand, from as far as the
                g_sgFree = true; g_sgAnchor = q.x + (past > 0.3f ? past : 0.3f);   //  hand has pulled it past the tug
                Buzz(0, 1600, 0.012);
                if (tugLogs++ < 8) Log("Physical reload: shotgun slide pulled free (%s, hand at %.2f m/s)", locked ? "a live shell in" : "unloaded", g_sgVel);
            } else if (g_sgVel < tug[1] && dt > 0.0f) {
                g_sgAnchor -= d * (1.0f - expf(-dt / 0.25f));
            }
            c->pump = 0.0f;
        }
        if (g_sgFree) {
            float p = g_sgAnchor - q.x;
            if (p > kSgStroke) { g_sgAnchor = q.x + kSgStroke; p = kSgStroke; }   // (past the back: it comes along)
            if (p <= 0.0f) { p = 0.0f; g_sgFree = false; g_sgAnchor = q.x; }      // home: at rest again
            c->pump = p;
        }
    } else {
        g_sgFree = false;
        if (c->pump > 0.0f) {                                           // let go: it springs forward
            c->pump -= dt * kSgStroke / 0.07f;
            if (c->pump < 0.0f) c->pump = 0.0f;
        }
    }
    if (hold && c->pump != was) SgFeel(c->pump - was);
    g_sgHold = hold;
    g_sgPumpCfg = w;
    g_sgPumpM = (can && kk > 0.0f) ? c->pump * kk / g_cfg.worldScale : 0.0f;
    g_sgPumpW = (can && kk > 0.0f) ? c->pump * kk : 0.0f;
    static int logs = 0;
    if (c->pump >= 0.85f * kSgStroke && !c->pumpBack) {
        c->pumpBack = true;
        SgPumpSound(true);
        Buzz(0, 2600, 0.025); Buzz(1, 1400, 0.015);
        if (c->spent) {                                                 // the spent case out of the top (the game's own effect)
            c->spent = false; g_sgCaseReq = true; c->landAt = now + 0.55;
        } else if (c->chambered && c->rounds > 0 && !g_cfg.sgPumpLock) {   // a live one in the chamber: it comes out (back in your
            c->chambered = false; --c->rounds;                          // reserve) - and falls
            V3 L2, U2; SgRollAxes(g, 0.0f, L2, U2);
            V3 P = SgPt(g, 0.0f, kSgEjectPt[0], kSgEjectPt[1], kSgEjectPt[2] + 2.0f);
            float ws = g_cfg.worldScale;
            V3 vel = add(add(add(HandVelWorld(1), mul(g.R, 0.9f * ws)), mul(g.U, 1.1f * ws)), mul(g.F, -0.15f * ws));
            SpawnLoose(c->kind, P, L2, g.F, U2, kk, vel, add(mul(g.F, 7.0f), mul(g.U, 3.0f)), 1.0f);
            if (logs++ < 12) Log("Physical reload: pumped with a live shell in the chamber - it pops out (back in your reserve)");
        }
    } else if (c->pump <= 0.15f * kSgStroke && c->pumpBack) {
        c->pumpBack = false;
        SgPumpSound(false);
        c->pump = 0.0f; g_sgFree = false; g_sgAnchor = q.x;            // (it snaps home and rests - the hand's bounce back
        g_sgHoldT = now;                                                //  off the stroke doesn't pull it free again)
        if (!c->chambered && c->rounds > 0) {
            c->chambered = true;
            SgReleaseShotDelay(c->weapon);
            if (eRTrig.down) g_sgTrigWait = true;                       // (a fresh pull fires it)
            Buzz(0, 3999, 0.04); Buzz(1, 3999, 0.045); BuzzLater(1, 0.06, 2000, 0.02);
            if (logs++ < 12) Log("Physical reload: shotgun pumped - a shell in the chamber (%d in the tube)", SgTube(c));
        } else {
            Buzz(0, 1200, 0.02); Buzz(1, 900, 0.015);
            if (logs++ < 12) Log("Physical reload: shotgun pumped - %s", c->chambered ? "already loaded" : "no shells in it");
        }
    }
    // (for the log: the trigger held on a loaded, ready shotgun that the game doesn't fire)
    static double heldSince = 0.0; static int dlogs = 0;
    if (eRTrig.down && Reload_CanFire() && Holster_GunOut()) {
        if (heldSince <= 0.0) heldSince = now;
        else if (now - heldSince > 0.8 && dlogs < 3) {
            ++dlogs; heldSince = now + 1e6;
            float* next; float t;
            const char* st = UE2_StateName(c->weapon);
            if (SgShotTimes(c->weapon, &next, &t)) Log("Physical reload: the shotgun is ready but the game hasn't fired it (its state '%s', next shot at %.2f, now %.2f)", st ? st : "?", *next, t);
            else Log("Physical reload: the shotgun is ready but the game hasn't fired it (its state '%s')", st ? st : "?");
        }
    } else heldSince = 0.0;
}
// A shell pushed home into the window (at insertX along it, model units): it slides along the tube to its place. Keep
// your grip and the next one is in your fingers (the game's reload feeds them one after another without the hand going
// back) - lift it out of the window and push it in.
static void Sg_SeatShell(CellRec* c, double now, float insertX)
{
    if (c->rounds < c->clip) ++c->rounds;
    c->loadT = now; c->loadX = insertX;
    const TrMag* t = TrMagOf(c->kind);
    Snd(SndOr(t->sSeat, g_cfg.sndSeat));
    Buzz(0, 3999, 0.035); Buzz(1, 2400, 0.02);
    int total = AmmoTotal(c->weapon), reserve = total < 0 ? 0 : total - c->rounds;
    static int logs = 0;
    if (logs++ < 10) Log("Physical reload: shotgun shell in - %d in the tube%s, %d left in your reserve", SgTube(c), c->chambered ? ", 1 in the chamber" : "", reserve);
    g_hcFreeT = now;
    if (eLGrip.down && c->rounds < c->clip && reserve > 0) { g_hcState = HC_HELD; g_sgClear = false; }
    else { g_hcState = HC_NONE; g_braceBlock = true; }
}
// The game tick: the spent case's effect (spawned as the game's own spawns are), and its sounds looked up.
static void Sg_GameTick()
{
    CellRec* c = CurCell();
    if (!c || !c->init || !IsSgShell(c->kind)) { g_sgCaseReq = false; return; }   // (another gun out: that case is long gone)
    if (!g_sgCockSnd) g_sgCockSnd = UE2_FindSound(kSgCock);
    if (!g_sgCaseSnd) g_sgCaseSnd = UE2_FindSound(kSgCaseLand);
    if (!g_sgCaseReq) return;
    g_sgCaseReq = false;
    SmgFrame g;
    if (!Holster_GunOut() || !g_viewActor || !SmgGunFrame(g)) return;
    static ClassRef ref = { nullptr, 0, false };
    void* cls = LiveClass(ref, "CTEffects.Shell_Shotgun");
    if (!ref.logged) { ref.logged = true; Log("Physical reload: the shotgun's spent case effect %s", cls ? "found" : "NOT found (no case flies out)"); }
    if (!cls) return;
    V3 P = SgPt(g, 0.0f, kSgEjectPt[0], kSgEjectPt[1], kSgEjectPt[2]);
    FVector loc = { P.x, P.y, P.z };
    void* e = UE2_Spawn(g_viewActor, cls, loc, RotFromAxes(g.F, g.U));
    static int logs = 0;
    if (logs++ < 3) Log("Physical reload: shotgun spent case %s", e ? "out" : "NOT spawned");
}
// The game's own pumping after each shot (its fire animation: the pump sound, the case flying out, the case landing)
// is let go while you pump it yourself - sound (ue2.cpp's CheckHearSound hook) and effect (its AnimNotify_Effect hook).
// Only in the fire animation's time after a shot (its other animations - drawing the gun - keep their pump sound).
static bool SgActiveFor(void* actor)
{
    if (!actor) return false;
    DWORD now = GetTickCount();
    for (int i = 0; i < g_numCells; ++i) {
        const CellRec& r = g_cells[i];
        if (!r.init || !IsSgShell(r.kind) || !r.shotMs || now - r.shotMs > 2300) continue;
        if (r.weapon == actor || (actor == g_viewActor && r.weapon == g_weaponActor)) return true;   // (its notifies: the gun's,
    }                                                                                               //  or your body's)
    return false;
}
static bool Sg_DropGameSound(void* actor, void* sound)
{
    if (!sound || (sound != g_sgCockSnd && sound != g_sgCaseSnd) || !SgActiveFor(actor)) return false;
    static int logs = 0;
    if (logs++ < 2) Log("Physical reload: the shotgun's own pumping sound let go - you pump it");
    return true;
}
bool Motion_EffectFilter(void* owner, void* effectClass)
{
    if (!effectClass || !SgActiveFor(owner)) return false;
    const char* nm = UE2_ObjName(effectClass);
    if (!nm || _stricmp(nm, "Shell_Shotgun") != 0) return false;
    static int logs = 0;
    if (logs++ < 2) Log("Physical reload: the shotgun's own spent case let go - it comes out as you pump");
    return true;
}
// The trigger on a shotgun that needs pumping (for the log).
static bool Sg_NeedsPump()
{
    CellRec* c = CurCell();
    return c && c->init && IsSgShell(c->kind) && !c->chambered && c->rounds > 0 && c->roll < 0.5f;
}
static bool Sg_PumpHeld() { return g_sgHold; }
// No brace on the shotgun while its barrel assembly is rolled over (its handle is up there).
static bool Sg_BlocksBrace()
{
    CellRec* c = CurCell();
    return c && c->init && IsSgShell(c->kind) && (c->roll > 0.5f || c->rollDur > 0.0f);
}
// ---- the concussion rifle: its body breaking open off its grip, and its cell (SmgFrame / SmgGunFrame / SmgPt: the
// held gun's frame). Its body, swung down `deg`: the model's x and z axes (the left, y, is the hinge's axis).
static void CcBodyAxes(const SmgFrame& g, float deg, V3& X, V3& Z)
{
    float a = deg * kDeg, c = cosf(a), sn = sinf(a);
    X = sub(mul(g.F, c), mul(g.U, sn));
    Z = add(mul(g.F, sn), mul(g.U, c));
}
static float CcSlideAt(float deg) { return kCcSlide * (deg >= kCcSlideDeg ? 1.0f : deg <= 0.0f ? 0.0f : deg / kCcSlideDeg); }
// A point of the body (model coords, the gun shut) with the body broken open `deg`, in the world.
static V3 CcBodyPt(const SmgFrame& g, float deg, float x, float y, float z)
{
    V3 X, Z; CcBodyAxes(g, deg, X, Z);
    V3 H = SmgPt(g, kCcHinge[0] + CcSlideAt(deg), kCcHinge[1], kCcHinge[2]);
    float kk = g.k * g.s;
    return add(H, mul(add(add(mul(X, x - kCcHinge[0]), mul(g.R, -(y - kCcHinge[1]))), mul(Z, z - kCcHinge[2])), kk));
}
// The gun's model (whose cell is drawn alone, filter 21) placed so that its cell is at this pose (cell bone, TrMag seat).
static V3 CcModelOrigin(V3 O, V3 F, V3 R, V3 U, float k)
{
    const float* p = kTrMags[3].seat;
    return sub(O, mul(add(add(mul(F, p[0]), mul(R, -p[1])), mul(U, p[2])), k));
}
// Its body and cell can be drawn apart from its grip (main.cpp filters 18 - 21).
static bool CcCanApart() { return RCVR_CcCutOK() && SmgGunMesh(); }
static bool CcDrawnApart(CellRec* c)
{
    if (!c || !c->init || !IsCcCell(c->kind) || !Holster_GunOut() || !CcCanApart()) return false;
    SmgFrame g;
    return SmgGunFrame(g);
}
// Its cell's seat - risen out of it as far as the gun is broken open.
static bool CcSeatPose(V3& O, V3& F, V3& R, V3& U, float& k)
{
    CellRec* c = CurCell();
    SmgFrame g;
    if (!c || !IsCcCell(c->kind) || !SmgGunFrame(g)) return false;
    float deg = CcCanApart() ? c->roll : 0.0f;
    float lift = kCcLift * (deg >= 25.0f ? 1.0f : deg <= 0.0f ? 0.0f : deg / 25.0f);
    const float* p = kTrMags[3].seat;
    O = SmgPt(g, p[0], p[1], p[2] + lift);
    F = g.F; R = g.R; U = g.U; k = g.k * g.s;
    return k > 0.0f;
}
// The frame (F, R, U) turned `t` (0 - 1) of the way to (F2, R2, U2), the shortest way round.
static float Cmp(V3 v, int i) { return i == 0 ? v.x : i == 1 ? v.y : v.z; }
static void TurnToward(V3& F, V3& R, V3& U, V3 F2, V3 R2, V3 U2, float t)
{
    if (!(t > 0.0f)) return;
    if (t >= 1.0f) { F = F2; R = R2; U = U2; return; }
    const V3 a[3] = { F, R, U }, b[3] = { F2, R2, U2 };
    float q[3][3];                                           // the turn: F to F2, R to R2, U to U2 (sum of b a^T)
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) {
            float sum = 0.0f;
            for (int m = 0; m < 3; ++m) sum += Cmp(b[m], i) * Cmp(a[m], j);
            q[i][j] = sum;
        }
    float c = (q[0][0] + q[1][1] + q[2][2] - 1.0f) * 0.5f;
    c = c > 1.0f ? 1.0f : c < -1.0f ? -1.0f : c;
    float ang = acosf(c);
    if (ang < 1e-4f) return;
    V3 ax = v3(q[2][1] - q[1][2], q[0][2] - q[2][0], q[1][0] - q[0][1]);
    if (len(ax) < 1e-3f) {                                   // (half a turn: its axis from q + I)
        int best = 0; float bl = -1.0f;
        for (int j = 0; j < 3; ++j) {
            float l = len(v3(q[0][j] + (j == 0 ? 1.0f : 0.0f), q[1][j] + (j == 1 ? 1.0f : 0.0f), q[2][j] + (j == 2 ? 1.0f : 0.0f)));
            if (l > bl) { bl = l; best = j; }
        }
        ax = v3(q[0][best] + (best == 0 ? 1.0f : 0.0f), q[1][best] + (best == 1 ? 1.0f : 0.0f), q[2][best] + (best == 2 ? 1.0f : 0.0f));
    }
    ax = norm(ax);
    float r = ang * t;
    F = RotAxis(F, ax, r); R = RotAxis(R, ax, r); U = RotAxis(U, ax, r);
}
// The gun's model for its cells (in your hand, dropped): the held one's, or - with another gun out - found by name
// in the game tick (Cc_GameTick) while any are about.
static void*    g_ccSM = nullptr;
static unsigned g_ccSMGen = 0;
static void* CcMesh()
{
    CellRec* c = CurCell();
    if (c && IsCcCell(c->kind)) if (void* sm = SmgGunMesh()) return sm;
    return (g_ccSM && g_ccSMGen == UE2_ObjectsGen()) ? g_ccSM : nullptr;
}
static void CcLock(CellRec* c)                                   // swung back up: it latches shut
{
    c->roll = 0.0f; c->rollDur = 0.0f; c->rollPush = false; c->popAt = 0.0;
    Snd(SndOr("GEN_Sound.Foley_Movement.fol_GEN_concRflRldSeq_04", g_cfg.sndAttachLock));
    Buzz(0, 3999, 0.05); Buzz(1, 3999, 0.06); BuzzLater(1, 0.08, 1800, 0.03);
    static int logs = 0;
    if (logs++ < 8) Log("Physical reload: concussion rifle shut%s", c->in ? (c->rounds > 0 ? " - ready to fire" : " - but its cell is spent") : " - no cell in it");
}
// Every frame with it in your hand: its body swinging, the steam, the old cell springing out.
static void Cc_Tick(CellRec* c, double now)
{
    if (c->rollDur > 0.0f) {
        float t = (float)((now - c->rollT0) / c->rollDur);
        if (t >= 1.0f) {
            c->roll = c->rollTo; c->rollDur = 0.0f;
            if (c->rollTo <= 0.0f) { if (c->lockSound) CcLock(c); else c->roll = 0.0f; }
            else Buzz(1, 2600, 0.03);                                  // (right down: it stops)
        } else if (t > 0.0f) {
            float e = t * t * (3.0f - 2.0f * t);
            c->roll = c->rollFrom + (c->rollTo - c->rollFrom) * e;
        }
    }
    if (!Holster_GunOut()) { c->steamAt = 0.0; return; }       // (the gun on your body: its cell springs out once it's back)
    static double cantSince = 0.0;                               // (as the shotgun's: a body that can't be shown open is shut)
    if (CcCanApart()) cantSince = 0.0;
    else if (cantSince <= 0.0) cantSince = now;
    if (cantSince > 0.0 && now - cantSince > 0.5 && c->roll > 0.0f && c->rollDur <= 0.0f) { c->roll = 0.0f; c->rollPush = false; }
    if (c->steamAt > 0.0 && now >= c->steamAt) { if (now - c->steamAt < 0.3) g_ccSteamReq = true; c->steamAt = 0.0; }   // (not late)
    if (c->popAt > 0.0 && now >= c->popAt && c->rollDur <= 0.0f) { c->popAt = 0.0; if (c->in && c->roll > 30.0f) Eject(c); }
}
// B: shut, it breaks open (unlatching, sliding forward, swinging down) and its cell springs out; open, it swings back
// up and latches. (If it can't be shown apart, B simply ejects the cell.)
static void Cc_B(CellRec* c, double now)
{
    if (c->rollDur > 0.0f || c->popAt > 0.0 || g_hcState == HC_ENGAGED) return;   // (swinging, its cell on its way out, a cell
    static int logs = 0;                                                           //  going in)
    if (!CcCanApart()) {
        if (c->in) Eject(c); else Buzz(1, 500, 0.012);
        return;
    }
    if (c->roll < 1.0f) {
        SgRollMove(c, kCcOpen, 0.30f, false);
        CcSound(kCcSndOpen, true);
        c->steamAt = now + 0.06;                                 // (its seat vents as it unlatches)
        if (c->in) c->popAt = now + 0.36;
        Buzz(1, 3999, 0.02);                                     // the latch letting go (its swing's end: Cc_Tick)
        if (logs++ < 8) Log("Physical reload: concussion rifle broken open%s", c->in ? " - its cell springs out" : " (no cell in it)");
    } else {
        SgRollMove(c, 0.0f, 0.10f + 0.12f * c->roll / kCcOpen, true);
        if (logs++ < 8) Log("Physical reload: concussion rifle shut with B");
    }
}
// Your free hand on its broken-open body: push it back up (it follows your hand, from below or behind, the way it
// shuts) and it latches; or squeeze your grip on it and it swings up by itself.
static bool Cc_BodyHand(CellRec* c)                              // true: that squeeze went to the body
{
    Hand& fh = g_hand[0];
    if (c->roll < 1.0f || c->rollDur > 0.0f || !fh.grip.valid || g_twoHanded || Module_Busy() || Grenade_Busy(0) || Scav_HandBusy(0)) {
        c->rollPush = false; return false;
    }
    SmgFrame g;
    if (!SmgGunFrame(g)) { c->rollPush = false; return false; }
    V3 q = SmgLocal(g, ToWorldPos(fh.grip.pos));                     // the hand in the gun's frame
    float rx = q.x - (kCcHinge[0] + CcSlideAt(c->roll)), ry = q.y - kCcHinge[1], rz = q.z - kCcHinge[2];
    float dist = sqrtf(rx * rx + rz * rz);
    float phi = atan2f(-rz, rx) / kDeg;                              // degrees below the gun's line ahead of the hinge (the
                                                                     // body is c->roll down)
    bool zone = fabsf(ry) < 12.0f && dist > 14.0f && dist < 72.0f && phi > -25.0f && phi < c->roll + 45.0f;
    float dperp = dist * sinf((phi - c->roll) * kDeg);              // + below / behind the body: the side you push it up from
    bool pouch = InPouch(fh.grip.pos) && !c->in;                    // (at your chest for a cell: that squeeze takes one)
    if (zone && eLGrip.pressed && !pouch && dperp > -8.0f && dperp < 16.0f) {   // a squeeze on it: it swings up by itself
        SgRollMove(c, 0.0f, 0.06f + 0.14f * c->roll / kCcOpen, true);
        g_braceBlock = true;                                        // (that squeeze isn't a brace,
        g_hcFreeT = NowSec();                                       //  nor a punch)
        Buzz(0, 2000, 0.02);
        return true;
    }
    if (!c->rollPush) {
        if (zone && dperp > -3.0f && dperp < 14.0f) {               // touching it (your grip point is in your fist; the body's
            c->rollPush = true; c->rollOff = phi - c->roll;          //  underside is 7 - 14 units below its hinge's line)
            if (c->rollOff < 0.0f) c->rollOff = 0.0f;
            g_hcFreeT = NowSec();
            Buzz(0, 900, 0.012);
        }
        return false;
    }
    if (!zone || phi - c->rollOff > c->roll + 15.0f) { c->rollPush = false; return false; }   // your hand came away from it
    g_hcFreeT = NowSec();                                           // (shoving it up isn't a punch)
    float want = phi - c->rollOff;
    if (want < c->roll) {
        c->roll = want < 0.0f ? 0.0f : want;
        if (c->roll <= 6.0f) CcLock(c);
    }
    return false;
}
// The game tick: its model looked up while its cells are about (in your hand or dropped, with another gun out), the
// steam out of its seat (the game's own DC-17 cell steam, as its reload has it).
static void CcSteam()
{
    static ClassRef ref = { nullptr, 0, false };
    void* cls = LiveClass(ref, "CTEffects.DC_17_MagSteam");
    if (!ref.logged) { ref.logged = true; Log("Physical reload: the concussion rifle's cell steam %s", cls ? "found" : "NOT found (no steam)"); }
    SmgFrame g;
    if (!cls || !g_viewActor || !SmgGunFrame(g)) return;
    V3 P = SmgPt(g, kCcSteam[0], kCcSteam[1], kCcSteam[2]);
    FVector loc = { P.x, P.y, P.z };
    void* e = UE2_Spawn(g_viewActor, cls, loc, RotFromAxes(g.F, g.U));
    static int logs = 0;
    if (logs++ < 2) Log("Physical reload: concussion rifle steam %s", e ? "spawned" : "NOT spawned");
}
static void Cc_GameTick()
{
    CellRec* c = CurCell();
    bool about = (c && IsCcCell(c->kind)) || (g_hcState != HC_NONE && IsCcCell(g_hcKind));
    for (int i = 0; i < g_numLoose && !about; ++i) about = IsCcCell(g_loose[i].kind);
    if (about && !(c && IsCcCell(c->kind)) && !(g_ccSM && g_ccSMGen == UE2_ObjectsGen())) {
        static DWORD nextTry = 0;
        if ((int)(GetTickCount() - nextTry) >= 0) {
            nextTry = GetTickCount() + 1000;
            g_ccSM = UE2_FindStaticMesh("TrandoshanConc", nullptr); g_ccSMGen = UE2_ObjectsGen();
        }
    }
    if (c && IsCcCell(c->kind)) { if (void* sm = SmgGunMesh()) { g_ccSM = sm; g_ccSMGen = UE2_ObjectsGen(); } }
    if (g_ccSteamReq) { g_ccSteamReq = false; if (c && IsCcCell(c->kind) && Holster_GunOut()) CcSteam(); }
}
// The gun in your hand is open for reloading: the SMG's latch up, the shotgun rolled over, the concussion rifle broken
// open (the free hand's quick moves then are loading it - flicking it shut too - not knife strikes).
static bool Reload_GunOpen()
{
    CellRec* c = CurCell();
    if (!c || !c->init || !Holster_GunOut()) return false;
    if (IsSmgClip(c->kind)) return c->latch > 1.0f || c->latchDur > 0.0f;
    if (IsSgShell(c->kind) || IsCcCell(c->kind)) return c->roll > 0.5f || c->rollDur > 0.0f;
    return false;
}
// No brace on it while it's broken open (its barrel hangs down).
static bool Cc_BlocksBrace()
{
    CellRec* c = CurCell();
    return c && c->init && IsCcCell(c->kind) && (c->roll > 0.5f || c->rollDur > 0.0f);
}
// What the canvas hook draws for it (with the held gun's actor): broken open, its body swung down off the grip (the gun
// itself drawn as its grip alone then: Motion_HideGunMag) and its cell risen in its seat; its cells in your hand and
// dropped - all the gun's own model, filtered to that part.
static int Cc_Draws(HolsterDraw* out, int max)
{
    void* sm = CcMesh();
    if (max <= 0 || !sm) return 0;
    CellRec* c = CurCell();
    void* skins = (c && IsCcCell(c->kind)) ? g_heldTPDef : nullptr;
    int n = 0;
    auto put = [&](V3 O, V3 X, V3 Z, float scale, int filter) {
        if (n >= max || !(scale > 0.0f)) return;
        HolsterDraw& d = out[n++];
        d.sm = sm; d.skinsFrom = skins; d.loc.X = O.x; d.loc.Y = O.y; d.loc.Z = O.z; d.rot = RotFromAxes(X, Z); d.scale = scale; d.filter = filter;
    };
    auto cell = [&](V3 O, V3 F, V3 R, V3 U, float k) { put(CcModelOrigin(O, F, R, U, k), F, U, k, 21); };
    SmgFrame g;
    if (CcDrawnApart(c) && SmgGunFrame(g) && (c->roll > 0.3f || c->rollDur > 0.0f)) {
        V3 X, Z; CcBodyAxes(g, c->roll, X, Z);
        put(CcBodyPt(g, c->roll, 0.0f, 0.0f, 0.0f), X, Z, g.k * g.s, 20);
        V3 O, F, R, U; float k;
        if (c->in && CcSeatPose(O, F, R, U, k)) {
            double age = NowSec() - g_catchSlideT0;             // (one let go of on its way in slides home)
            if (age >= 0.0 && age < 0.1) {
                float r = 1.0f - (float)(age / 0.1); r *= r;
                O = add(O, mul(add(add(mul(F, g_catchSlide.x), mul(R, g_catchSlide.y)), mul(U, g_catchSlide.z)), r));
            }
            cell(O, F, R, U, k);
        }
    }
    if (g_hcState != HC_NONE && IsCcCell(g_hcKind) && HolsterDrawn(g_hcKind) && g_hcK > 0.0f) cell(g_hcO, g_hcF, g_hcR, g_hcU, g_hcK);
    for (int i = 0; i < g_numLoose; ++i) { const Loose& L = g_loose[i]; if (IsCcCell(L.kind) && HolsterDrawn(L.kind)) cell(L.o, L.F, L.R, L.U, L.k); }
    return n;
}
// ---- the Wookiee bowcaster: its magazine bar, the gun model's own (main.cpp filters 22 - 23)
static const TrMag* BcMag() { for (int i = 0; i < kNumTrMags; ++i) if (kTrMags[i].style == 4) return &kTrMags[i]; return nullptr; }
// The gun's model placed so that its bar is at this pose (the bar's bone: its TrMag seat).
static V3 BcModelOrigin(V3 O, V3 F, V3 R, V3 U, float k)
{
    const TrMag* t = BcMag();
    const float* p = t ? t->seat : kBcShellMid;
    return sub(O, mul(add(add(mul(F, p[0]), mul(R, -p[1])), mul(U, p[2])), k));
}
// Its model for its bars (in your hand, dropped): the held one's, or - with another gun out - found by name in the game
// tick (Bc_GameTick) while any are about.
static void*    g_bcSM = nullptr;
static unsigned g_bcSMGen = 0;
static void* BcMesh()
{
    CellRec* c = CurCell();
    if (c && IsBcShell(c->kind)) if (void* sm = SmgGunMesh()) return sm;
    return (g_bcSM && g_bcSMGen == UE2_ObjectsGen()) ? g_bcSM : nullptr;
}
// A bar let go of on its way in slides the last bit home (a tenth of a second from when it seated).
static bool BcSliding() { double a = NowSec() - g_catchSlideT0; return a >= 0.0 && a < 0.1; }
// B: its catch lets go - the bar twists in its channel and springs out a moment later (Bc_Tick). Not while you're
// drawing a shot (the bowcaster fires as the trigger lets go: that would loose it).
static void Bc_B(CellRec* c, double now)
{
    static int logs = 0;
    if (c->popAt > 0.0) return;                                  // (already on its way out)
    if (!c->in) { Buzz(1, 500, 0.012); return; }
    if (eRTrig.down && c->rounds > 0) {                         // (the trigger held on a bar with shots in it: drawing one)
        Buzz(1, 500, 0.012);
        if (logs++ < 8) Log("Physical reload: bowcaster - let go of the trigger first (it fires as the trigger lets go)");
        return;
    }
    c->popAt = now + kBcPopDelay;
    BcSound(kBcSndPop, true);
    Buzz(1, 3999, 0.02);
    if (logs++ < 8) Log("Physical reload: bowcaster magazine let go%s", c->rounds > 0 ? "" : " (empty)");
}
static void Bc_Tick(CellRec* c, double now)
{
    if (!Holster_GunOut()) return;                               // (holstered: it springs out once it's back in your hand)
    if (c->popAt > 0.0 && now >= c->popAt) { c->popAt = 0.0; if (c->in) Eject(c); }
}
static void Bc_GameTick()
{
    CellRec* c = CurCell();
    bool about = (c && IsBcShell(c->kind)) || (g_hcState != HC_NONE && IsBcShell(g_hcKind));
    for (int i = 0; i < g_numLoose && !about; ++i) about = IsBcShell(g_loose[i].kind);
    if (about && !(c && IsBcShell(c->kind)) && !(g_bcSM && g_bcSMGen == UE2_ObjectsGen())) {
        static DWORD nextTry = 0;
        if ((int)(GetTickCount() - nextTry) >= 0) {
            nextTry = GetTickCount() + 1000;
            g_bcSM = UE2_FindStaticMesh("WookieeBow", nullptr); g_bcSMGen = UE2_ObjectsGen();
        }
    }
    if (c && IsBcShell(c->kind)) { if (void* sm = SmgGunMesh()) { g_bcSM = sm; g_bcSMGen = UE2_ObjectsGen(); } }
}
// What the canvas hook draws for it: its bar twisting in its channel before it springs out, or sliding home - and in
// your hand and dropped (the gun's own model, its bar alone).
static int Bc_Draws(HolsterDraw* out, int max)
{
    void* sm = BcMesh();
    if (max <= 0 || !sm) return 0;
    CellRec* c = CurCell();
    void* skins = (c && IsBcShell(c->kind)) ? g_heldTPDef : nullptr;
    int n = 0;
    auto bar = [&](V3 O, V3 F, V3 R, V3 U, float k) {
        if (n >= max || !(k > 0.0f)) return;
        HolsterDraw& d = out[n++];
        V3 M = BcModelOrigin(O, F, R, U, k);
        d.sm = sm; d.skinsFrom = skins; d.loc.X = M.x; d.loc.Y = M.y; d.loc.Z = M.z; d.rot = RotFromAxes(F, U); d.scale = k; d.filter = 23;
    };
    if (c && c->init && IsBcShell(c->kind) && c->in && Holster_GunOut() && RCVR_BcCutOK() && (c->popAt > 0.0 || BcSliding())) {
        V3 O, F, R, U; float k;
        if (SeatPose(c->kind, O, F, R, U, k)) {
            if (c->popAt > 0.0) {                                // (its catch let go: twisting in its channel)
                float t = (float)((kBcPopDelay - (c->popAt - NowSec())) / 0.15); t = t < 0.0f ? 0.0f : t > 1.0f ? 1.0f : t;
                BcTwistPose(O, F, R, U, k, kBcTwist * t * (2.0f - t));
            } else {                                             // (sliding home)
                float r = 1.0f - (float)((NowSec() - g_catchSlideT0) / 0.1); r = r < 0.0f ? 0.0f : r * r;
                O = add(O, mul(add(add(mul(F, g_catchSlide.x), mul(R, g_catchSlide.y)), mul(U, g_catchSlide.z)), r));
            }
            bar(O, F, R, U, k);
        }
    }
    if (g_hcState != HC_NONE && IsBcShell(g_hcKind) && HolsterDrawn(g_hcKind) && g_hcK > 0.0f) bar(g_hcO, g_hcF, g_hcR, g_hcU, g_hcK);
    for (int i = 0; i < g_numLoose; ++i) { const Loose& L = g_loose[i]; if (IsBcShell(L.kind) && HolsterDrawn(L.kind)) bar(L.o, L.F, L.R, L.U, L.k); }
    return n;
}
// ---- the Wookiee rocket launcher: its revolving drum, the gun model's own (main.cpp filters 24 - 27)
// Its model for its drums (in your hand, dropped): the held one's, or - with another gun out - found by name in the game
// tick (Rl_GameTick) while any are about.
static void*    g_rlSM = nullptr;
static unsigned g_rlSMGen = 0;
static void* RlMesh()
{
    CellRec* c = CurCell();
    if (c && IsRlDrum(c->kind)) if (void* sm = SmgGunMesh()) return sm;
    return (g_rlSM && g_rlSMGen == UE2_ObjectsGen()) ? g_rlSM : nullptr;
}
// The gun's model placed so that its drum is at this pose (the middle of its axle: its TrMag seat).
static V3 RlModelOrigin(const TrMag* t, V3 O, V3 F, V3 R, V3 U, float k)
{
    return sub(O, mul(add(add(mul(F, t->seat[0]), mul(R, -t->seat[1])), mul(U, t->seat[2])), k));
}
// B: its catch lets go - the drum slides forward off its axle and comes away a moment later (Rl_Tick). Not while you're
// aiming a shot (it fires as the trigger lets go: that would loose a rocket from a drum on its way off).
static void Rl_B(CellRec* c, double now)
{
    static int logs = 0;
    if (c->popAt > 0.0) return;                                  // (already on its way off)
    if (!c->in) { Buzz(1, 500, 0.012); return; }
    if (eRTrig.down && c->rounds > 0) {                         // (the trigger held on a loaded drum: aiming a shot)
        Buzz(1, 500, 0.012);
        if (logs++ < 8) Log("Physical reload: rocket launcher - let go of the trigger first (it fires as the trigger lets go)");
        return;
    }
    c->popAt = now + kRlPopDelay;                                // (just after a salvo: it comes off once its rockets have gone,
                                                                 //  Rl_Tick)
    const TrMag* t = TrMagOf(c->kind);
    Snd(SndOr(t ? t->sEject : "", g_cfg.sndEject));             // the catch: a click-clack...
    Snd(SndOr(kRlRattle, ""));                                   // ...and the drum rattling off its axle
    Buzz(1, 3999, 0.02); BuzzLater(1, 0.07, 2600, 0.02);
    if (logs++ < 8) Log("Physical reload: rocket drum let go%s", c->rounds > 0 ? "" : " (empty)");
}
// Every frame with it in your hand: its drum coming off, its rockets settling after a turn.
static void Rl_Tick(CellRec* c, double now)
{
    if (c->spinClick && now - c->spinT0 >= kRlSpinDur) {         // (turned round to the next rocket: a light click)
        c->spinClick = false;
        if (Holster_GunOut() && c->in && c->rounds > 0) Buzz(1, 1600, 0.012);
    }
    if (!Holster_GunOut()) return;                               // (holstered: it comes away once it's back in your hand)
    if (c->popAt > 0.0 && RlSalvoGoing(c)) { c->popAt = now + kRlPopDelay; return; }   // (a salvo on its way: the drum stays
    if (c->popAt > 0.0 && now >= c->popAt) { c->popAt = 0.0; if (c->in) Eject(c); }   //  home until its rockets have gone)
}
// The game tick: its model looked up while its drums are about, its own first-person rocket shells hidden.
static void Rl_GameTick()
{
    RlShellsHide();
    CellRec* c = CurCell();
    bool about = (c && IsRlDrum(c->kind)) || (g_hcState != HC_NONE && IsRlDrum(g_hcKind));
    for (int i = 0; i < g_numLoose && !about; ++i) about = IsRlDrum(g_loose[i].kind);
    if (about && !(c && IsRlDrum(c->kind)) && !(g_rlSM && g_rlSMGen == UE2_ObjectsGen())) {
        static DWORD nextTry = 0;
        if ((int)(GetTickCount() - nextTry) >= 0) {
            nextTry = GetTickCount() + 1000;
            g_rlSM = UE2_FindStaticMesh("WookieeRocket", nullptr); g_rlSMGen = UE2_ObjectsGen();
        }
    }
    if (c && IsRlDrum(c->kind)) { if (void* sm = SmgGunMesh()) { g_rlSM = sm; g_rlSMGen = UE2_ObjectsGen(); } }
}
// What the canvas hook draws for it: its drum in the gun (the gun itself drawn without it: Motion_HideGunMag) - sliding
// off its axle as its catch lets go, or sliding home - and in your hand and dropped. A drum is its frame, and its rockets
// one by one (the one in its bottom tube, turned round its axle to each tube that has one); a full one standing still,
// the whole drum at once.
static int Rl_Draws(HolsterDraw* out, int max)
{
    void* sm = RlMesh();
    const TrMag* t = RlMag();
    if (max <= 0 || !sm || !t) return 0;
    CellRec* c = CurCell();
    bool held = c && c->init && IsRlDrum(c->kind);
    void* skins = held ? g_heldTPDef : nullptr;
    int n = 0;
    auto put = [&](V3 O, V3 F, V3 R, V3 U, float k, int filter) {
        if (n >= max || !(k > 0.0f)) return;
        HolsterDraw& d = out[n++];
        V3 M = RlModelOrigin(t, O, F, R, U, k);
        d.sm = sm; d.skinsFrom = skins; d.loc.X = M.x; d.loc.Y = M.y; d.loc.Z = M.z; d.rot = RotFromAxes(F, U); d.scale = k; d.filter = filter;
    };
    auto drum = [&](V3 O, V3 F, V3 R, V3 U, float k, int rockets, float spin) {
        if (n >= max) return;
        if (rockets >= 5 && fabsf(spin) < 0.01f) { put(O, F, R, U, k, 27); return; }
        put(O, F, R, U, k, 25);
        for (int s = 0; s < rockets && s < 5; ++s) {             // (turned about its axle: through its seat, along F - the
            float a = (spin - 72.0f * (float)s) * kDeg;          //  gun's left side going up for a positive turn)
            float ca = cosf(a), sa = sinf(a);
            put(O, F, sub(mul(R, ca), mul(U, sa)), add(mul(R, sa), mul(U, ca)), k, 26);
        }
    };
    if (held && c->in && Holster_GunOut() && RCVR_RlCutOK()) {
        V3 O, F, R, U; float k;
        if (SeatPose(c->kind, O, F, R, U, k)) {
            double now = NowSec();
            if (c->popAt > 0.0) {                                // (its catch let go: sliding forward off its axle)
                float s = (float)((kRlPopDelay - (c->popAt - now)) / kRlPopDelay); s = s < 0.0f ? 0.0f : s > 1.0f ? 1.0f : s;
                O = add(O, mul(F, kRlSlide * s * s * k));
            } else {                                             // (one let go of on its way in: sliding home)
                double age = now - g_catchSlideT0;
                if (age >= 0.0 && age < 0.1) {
                    float r = 1.0f - (float)(age / 0.1); r *= r;
                    O = add(O, mul(add(add(mul(F, g_catchSlide.x), mul(R, g_catchSlide.y)), mul(U, g_catchSlide.z)), r));
                }
            }
            drum(O, F, R, U, k, c->rounds, RlSpinNow(c));
        }
    }
    if (g_hcState != HC_NONE && IsRlDrum(g_hcKind) && g_hcK > 0.0f)   // in your hand: as many rockets as it'll hold
        drum(g_hcO, g_hcF, g_hcR, g_hcU, g_hcK, RlHandRockets(), 0.0f);
    for (int i = g_numLoose - 1; i >= 0; --i) {                  // dropped (the newest first: if there are too many, the
        const Loose& L = g_loose[i];                             //  oldest go undrawn)
        if (IsRlDrum(L.kind)) drum(L.o, L.F, L.R, L.U, L.k, (int)(L.fill * 5.0f + 0.5f), 0.0f);
    }
    return n;
}
// ---- the bowcaster's charged shot (the game's "skewer"): the trigger held for a second charges a bolt worth three of
// its shots that skewers what it hits and drags it along; letting go fires it (a quick pull fires an ordinary bolt).
// The game charges it only while you look through the bowcaster's zoom (Bowcaster.bZoomSkewer), which VR has no use
// for: with BowcasterChargedShot on, that's switched off on the bowcaster in your hand. Its own script does the rest -
// Fire starts the charge, a timer readies the skewer a second later (BowcasterAmmo.bSkewerReady) as long as the clip
// holds three shots (RCVR keeps a bar of two from offering it: Reload_GameTick), StopFire looses it and takes the three
// shots. The game's charge glow (Weapon.BreechEffect) is fixed to its first-person gun, which VR doesn't draw - it would
// hang in front of your face: it's hidden, and the charge is felt in the gun hand instead (a rising buzz, a double pulse
// once it's ready, a light hum while you hold it ready, a heavy kick as it goes).
struct BcChargeOffs { bool ok; int zoomOff, readyOff, chargeOff, breechOff, hiddenOff; uint32_t zoomMask, readyMask, hiddenMask; };
static BcChargeOffs g_bco = {};
static bool     g_bcoTried = false;
static DWORD    g_bcoNextTry = 0;
static void*    g_bcZoomCleared = nullptr;      // the bowcaster whose zoom requirement RCVR switched off
static void* BcHeld()
{
    void* w = (g_weaponActor && GetTickCount() - g_weaponSeenMs <= 300) ? g_weaponActor : PawnWeapon();
    if (!w || !UE2_IsLive(w)) return nullptr;
    void* cls = IsBadReadPtr((uint8_t*)w + 0x24, 4) ? nullptr : *(void**)((uint8_t*)w + 0x24);   // (UObject::Class)
    static void* lastCls = nullptr; static unsigned lastGen = 0; static bool lastIs = false;
    if (cls != lastCls || lastGen != UE2_ObjectsGen()) {          // (the weapon itself - not its ammo, pickup or bolts)
        char c[64] = ""; UE2_ClassName(w, c, sizeof(c));
        lastCls = cls; lastGen = UE2_ObjectsGen(); lastIs = strcmp(c, "Bowcaster") == 0 || strcmp(c, "BowcasterMP") == 0;
    }
    return lastIs ? w : nullptr;
}
// Its properties, looked up the first time one is in your hand (the classes load with the gun).
static bool BcChargeOffsets()
{
    if (g_bco.ok) return true;
    if (g_bcoTried && (int)(GetTickCount() - g_bcoNextTry) < 0) return false;
    g_bcoTried = true; g_bcoNextTry = GetTickCount() + 15000;
    BcChargeOffs o = {};
    auto inRange = [](int v) { return v >= 0x28 && v < 0x1000; };
    bool zoom  = UE2_BoolProp("Bowcaster", "bZoomSkewer", o.zoomOff, o.zoomMask);
    bool ready = UE2_BoolProp("BowcasterAmmo", "bSkewerReady", o.readyOff, o.readyMask);
    o.chargeOff = UE2_PropOffsetIn("Inventory", "Charge");
    o.breechOff = UE2_PropOffsetIn("Weapon", "BreechEffect");
    bool hid = UE2_BoolProp("Actor", "bHidden", o.hiddenOff, o.hiddenMask);
    if (!hid || !inRange(o.breechOff)) o.breechOff = -1;
    if (!ready) o.readyOff = -1;                                     // (the charge only felt less: ready / rising)
    if (!inRange(o.chargeOff)) o.chargeOff = -1;
    o.ok = zoom;
    if (o.ok) {
        g_bco = o;
        Log("Bowcaster charged shot: bZoomSkewer bit 0x%X of +0x%X, bSkewerReady %s, Charge %s, its charge glow %s", o.zoomMask, o.zoomOff,
            o.readyOff >= 0 ? "found" : "NOT found", o.chargeOff >= 0 ? "found" : "NOT found", o.breechOff >= 0 ? "hidden in VR" : "can't be hidden");
    } else Log("Bowcaster charged shot: the bowcaster's properties weren't found - it charges only zoomed, as in the game");
    return o.ok;
}
// Every game tick: the zoom requirement off (or, the setting turned off, back as the bowcaster's class has it - also on
// one from a save made with it on, where the cleared bit was saved) on the bowcaster in your hand.
static void BcCharge_GameTick()
{
    void* w = BcHeld();
    if (!w || !BcChargeOffsets()) return;
    uint32_t* z = (uint32_t*)((uint8_t*)w + g_bco.zoomOff);
    if (g_cfg.bcChargedShot) {
        if (*z & g_bco.zoomMask) {
            *z &= ~g_bco.zoomMask; g_bcZoomCleared = w;
            static int logs = 0;
            if (logs++ < 4) Log("Bowcaster charged shot: on - hold the trigger about a second to charge it, let go to fire (three of its shots)");
        }
    } else if (!(*z & g_bco.zoomMask)) {
        static void* checked = nullptr; static unsigned checkedGen = 0;   // (the last one compared with its class)
        bool restore = w == g_bcZoomCleared;                         // the one RCVR cleared
        if (!restore && (w != checked || checkedGen != UE2_ObjectsGen())) {   // ...or one that came cleared (from a save)
            checked = w; checkedGen = UE2_ObjectsGen();
            void* cls = IsBadReadPtr((uint8_t*)w + 0x24, 4) ? nullptr : *(void**)((uint8_t*)w + 0x24);   // (UObject::Class)
            void* def = UE2_DefaultObject(cls);
            restore = def && !IsBadReadPtr((uint8_t*)def + g_bco.zoomOff, 4) && (*(uint32_t*)((uint8_t*)def + g_bco.zoomOff) & g_bco.zoomMask);
        }
        if (restore) {
            *z |= g_bco.zoomMask; g_bcZoomCleared = nullptr;
            Log("Bowcaster charged shot: off - it charges only zoomed again, as in the game");
        }
    }
}
// Every frame, after the fire key is set: its charge glow hidden, the charge in the gun hand.
static void BcCharge_Input(bool fireHeld)
{
    static bool wasHeld = false, wasReady = false;
    static double readyT = 0.0, lastCall = 0.0;
    double now = NowSec();
    if (now - lastCall > 0.1) wasHeld = wasReady = false;            // (a menu or the like in between: the fire key was let go)
    lastCall = now;
    void* w = (g_cfg.bcChargedShot && g_bco.ok) ? BcHeld() : nullptr;
    if (!w) { wasHeld = wasReady = false; return; }
    if (g_bco.breechOff >= 0) {                                      // (shown again by the game each time it starts a charge)
        void* e = *(void**)((uint8_t*)w + g_bco.breechOff);
        if (e && UE2_IsLive(e)) { uint32_t* h = (uint32_t*)((uint8_t*)e + g_bco.hiddenOff); if (!(*h & g_bco.hiddenMask)) *h |= g_bco.hiddenMask; }
    }
    void* ammo = IsBadReadPtr((uint8_t*)w + kOffAmmoType, 4) ? nullptr : *(void**)((uint8_t*)w + kOffAmmoType);
    bool ready = g_bco.readyOff >= 0 && ammo && UE2_IsLive(ammo) && ObjIs(ammo, "BowcasterAmmo") &&
                 (*(uint32_t*)((uint8_t*)ammo + g_bco.readyOff) & g_bco.readyMask) != 0;
    float charge = g_bco.chargeOff >= 0 ? *(float*)((uint8_t*)w + g_bco.chargeOff) : 0.0f;
    if (!(charge >= 0.0f)) charge = 0.0f;
    if (charge > 1.0f) charge = 1.0f;
    static int logs = 0;
    if (fireHeld && ready) {
        if (!wasReady) {                                             // charged: a double pulse
            readyT = now;
            Buzz(1, 3999, 0.045); BuzzLater(1, 0.10, 3999, 0.045);
            if (logs++ < 6) Log("Bowcaster charged shot: ready - let go of the trigger to fire it");
        } else if (now - readyT > 0.2) Buzz(1, 420, 0.03);         // held ready: a light hum
    } else if (fireHeld && charge > 0.02f && charge < 0.995f) {
        Buzz(1, (unsigned short)(220.0f + 1400.0f * charge * charge), 0.03);   // charging: rising
    } else if (!fireHeld && wasHeld && wasReady) {
        Buzz(1, 3999, 0.12);                                         // the charged bolt goes: a heavy kick
        if (logs++ < 6) Log("Bowcaster charged shot: fired");
    }
    wasHeld = fireHeld; wasReady = fireHeld && ready;
}
// Once per frame (from the input pump).
static void PreloadSounds()
{
    const char* p[] = { g_cfg.sndEject, g_cfg.sndGrab, g_cfg.sndEngage, g_cfg.sndSeat, g_cfg.sndDry, g_cfg.sndDrop, g_cfg.sndNoMag,
                        g_cfg.sndAttachEngage, g_cfg.sndAttachLock, g_cfg.sndAttachRelease };
    for (const char* s : p) UE2_FindSound(s);
    for (const TrMag& t : kTrMags) { UE2_FindSound(t.sEject); UE2_FindSound(t.sEngage); UE2_FindSound(t.sSeat); UE2_FindSound(t.sLand); }
    UE2_FindSound(kRlRattle);
}
// "Ammo first when reloading" (ReloadFirst): while the gun in your hand needs reloading - its cell, magazine, round, bar
// or drum out or empty, the shotgun rolled open or empty - and you have more, a squeeze of your free hand at your chest
// is for a new one: a grenade under that hand is passed over (Grenade_Input). Not while that hand braces the gun.
// (The DC-17m's attachments on your chest are only taken while one can go on the gun - Module_Input - so with its
// barrel or a module on, they never are in a cell's way.)
static bool Reload_AmmoFirst(V3 p)
{
    if (!g_cfg.reloadFirst || g_hcState != HC_NONE || g_twoHanded || !Holster_GunOut()) return false;
    CellRec* c = CurCell();
    if (!c || !c->init) return false;
    bool sg = IsSgShell(c->kind), cc = IsCcCell(c->kind);
    bool need = sg ? (c->rounds <= 0 || (Sg_BlocksBrace() && c->rounds < c->clip)) : (!c->in || c->rounds <= 0);
    if (!need) return false;
    int total = AmmoTotal(c->weapon);
    if (total - (c->in ? c->rounds : 0) <= 0) return false;              // (none left to take)
    if (!InPouch(p)) return false;
    return !BraceSqueezeAt(p) || (sg && Sg_BlocksBrace()) || (cc && Cc_BlocksBrace());   // (as Reload_Input takes it)
}
// ---- DC-17m blaster left-side charging handle active reload (BlasterChargingHandle)
// When the DC-17m blaster magazine runs dry, the 36-tri left-side charging handle (RCR weapons.usx sec 2,
// box x=[16.60..17.82], y=[-5.29..-3.26], z=[9.79..12.59]) locks forward +8.0 model units along +X (track slot x=16.21..26.41).
// After seating a fresh cell, grip the charging handle with the free hand and pull it back to chamber and fire.
static const float kBlBoltFwd    = 8.0f;
static const float kBlBoltUnlock = 1.2f;
static bool  g_blBoltGrab      = false;
static float g_blBoltAnchor    = 0.0f;
static bool  g_blBoltNear      = false;
static bool  g_blBoltDryPlayed = false;

static bool GunFrameT(V3& O, V3& X, V3& Y, V3& Z);   // (defined with physical attachments below)
static bool BlHandle_On(const CellRec* c)
{
    return c && c->init && c->kind == 0 && g_cfg.physicalReload && g_cfg.blasterChargingHandle && RCVR_BlHandleCutOK() && !BareCoreDrawn();
}
static bool BlHandleDrawnApart(const CellRec* c)
{
    return BlHandle_On(c) && (c->boltLocked || c->boltPos > 0.05f) && Holster_GunOut();
}
static bool BlHandle_Busy() { return g_blBoltGrab; }
static bool BlHandle_LockedLoaded()
{
    CellRec* c = CurCell();
    return BlHandle_On(c) && c->boltLocked && c->in && c->rounds > 0;
}
static bool BlHandle_PosT(const CellRec* c, V3& gO, V3& gX, V3& gY, V3& gZ, float& kM, V3& hPos)
{
    if (!c || !GunFrameT(gO, gX, gY, gZ)) return false;
    WeaponCfg* w = GetWeaponCfg(g_weaponName);
    kM = (w->scale * g_gameDS) / g_cfg.worldScale;
    if (!(kM > 0.0f)) return false;
    const float* hb = g_art.part[PART_BLHANDLE].box;
    const float cx = 0.5f * (hb[0] + hb[3]) + c->boltPos;
    const float cy = 0.5f * (hb[1] + hb[4]);              // negative Y = left side of the DC-17m barrel
    const float cz = 0.5f * (hb[2] + hb[5]);
    hPos = add(gO, mul(add(add(mul(gX, cx), mul(gY, cy)), mul(gZ, cz)), kM));
    return true;
}
static bool BlHandle_WantGrab()
{
    CellRec* c = CurCell();
    if (!BlHandle_On(c) || !c->boltLocked || !Holster_GunOut() || Reload_HoldsCell() || Module_Busy() || Grenade_Busy(0)) return false;
    Hand& fh = g_hand[0];
    if (!fh.grip.valid) return false;
    V3 gO, gX, gY, gZ, hPos; float kM = 0.0f;
    if (!BlHandle_PosT(c, gO, gX, gY, gZ, kM, hPos)) return false;
    return len(sub(fh.grip.pos, hPos)) < 0.095f;
}
static void BlHandle_Input(CellRec* c, float dt)
{
    if (!BlHandle_On(c) || !Holster_GunOut() || Reload_HoldsCell() || (Module_Busy() && !g_blBoltGrab) || Grenade_Busy(0)) {
        g_blBoltGrab = false; g_blBoltNear = false; g_blBoltDryPlayed = false;
        if (c && c->kind == 0) {
            float tgt = (c->boltLocked && g_cfg.blasterChargingHandle && RCVR_BlHandleCutOK()) ? kBlBoltFwd : 0.0f;
            float step = 60.0f * dt;
            if (fabsf(tgt - c->boltPos) <= step) c->boltPos = tgt;
            else c->boltPos += (tgt > c->boltPos ? step : -step);
        }
        return;
    }
    V3 gO, gX, gY, gZ, hPos; float kM = 0.0f;
    Hand& fh = g_hand[0];
    if (!fh.grip.valid || !BlHandle_PosT(c, gO, gX, gY, gZ, kM, hPos)) {
        g_blBoltGrab = false; g_blBoltNear = false;
        return;
    }
    const float dist = len(sub(fh.grip.pos, hPos));
    const bool isNear = c->boltLocked && dist < 0.095f;
    if (isNear && !g_blBoltNear && !g_blBoltGrab) Buzz(0, 800, 0.015);
    g_blBoltNear = isNear;
    if (!g_blBoltGrab && c->boltLocked && isNear && eLGrip.pressed) {
        g_blBoltGrab = true; g_blBoltDryPlayed = false;
        float hx = dot(sub(fh.grip.pos, gO), gX) / kM;
        g_blBoltAnchor = hx - c->boltPos;
        Buzz(0, 1800, 0.02);
        static int gl = 0; if (gl++ < 12) Log("Physical reload: gripping DC-17m charging handle");
    }
    if (g_blBoltGrab) {
        if (!eLGrip.down) {
            g_blBoltGrab = false; g_blBoltDryPlayed = false;
        } else {
            float hx = dot(sub(fh.grip.pos, gO), gX) / kM;
            float target = hx - g_blBoltAnchor;
            if (target < 0.0f) target = 0.0f;
            if (target > kBlBoltFwd) target = kBlBoltFwd;
            if (fabsf(target - c->boltPos) > 1.5f) Buzz(0, 600, 0.008);
            c->boltPos = target;
            if (c->boltPos <= kBlBoltUnlock) {
                if (c->in && c->rounds > 0) {
                    c->boltLocked = false; c->boltPos = 0.0f; g_blBoltGrab = false; g_braceBlock = true; g_blBoltDryPlayed = false;
                    Snd(g_cfg.sndAttachLock);
                    Buzz(0, 3200, 0.045); Buzz(1, 2600, 0.035);
                    static int ul = 0; if (ul++ < 12) Log("Physical reload: DC-17m charging handle pulled back - weapon chambered and ready to fire");
                } else if (!g_blBoltDryPlayed) {
                    g_blBoltDryPlayed = true;
                    Snd(g_cfg.sndDry);
                    Buzz(0, 1000, 0.02);
                    static int dl = 0; if (dl++ < 8) Log("Physical reload: DC-17m charging handle racked with no live cell - insert a fresh cell first");
                }
            } else {
                g_blBoltDryPlayed = false;
            }
            return;
        }
    }
    float tgt = c->boltLocked ? kBlBoltFwd : 0.0f;
    float step = 60.0f * dt;
    if (fabsf(tgt - c->boltPos) <= step) c->boltPos = tgt;
    else c->boltPos += (tgt > c->boltPos ? step : -step);
}

static void Reload_Input(float)
{
    static double lastT = 0;
    double now = NowSec();
    float dtp = lastT > 0 ? (float)(now - lastT) : 0.0f;    // fine-grained time step for the falling cells
    if (dtp > 0.1f) dtp = 0.1f;
    lastT = now;
    UpdateLoose(dtp);
    float ws = g_cfg.worldScale;
    if (Menu_IsOpen() || VR_InScreenMode() || g_calib || !g_hand[1].connected) return;   // paused: hold on to everything
    CellRec* c = CurCell();
    if (!c || !c->init) { DropHandCell(); g_sgHold = false; g_sgPumpM = 0.0f; g_sgPumpW = 0.0f; g_blBoltGrab = false; return; }   // (no shotgun pump / bolt in hand)
    BlHandle_Input(c, dtp);
    if (g_blBoltGrab) return;                                // free hand is racking the DC-17m charging handle
    {
        static bool preloaded = false; static void* forPC = nullptr;
        if (!preloaded || forPC != g_lastPC) { preloaded = true; forPC = g_lastPC; PreloadSounds(); }
    }
    if (g_hcState != HC_NONE && g_hcKind != c->kind) DropHandCell();      // switched guns: that cell doesn't fit

    // power-up: ticks in the gun hand as the charge comes up
    {
        static double nextTick = 0;
        double t = now - c->seatT;
        if (c->in && IsCell(c->kind) && t > 0.04 && t < 0.40 && now >= nextTick) { Buzz(1, (unsigned short)(500 + 2500 * t), 0.008); nextTick = now + 0.05; }
    }
    bool smg = IsSmgClip(c->kind);
    if (smg) {
        Smg_Tick(c, now);                                    // its latch swinging, its clip springing out, the steam
        Audio_Ready(SmgAudio());                             // (its recording read in the background as you first hold it)
    }
    bool sg = IsSgShell(c->kind);
    if (sg) {
        Sg_Tick(c, now);                                     // its barrel assembly rolling, a spent case landing
        Sg_Pump(c, now, dtp);                                // ...and your hand pumping it
        Audio_Ready(SgAudio());                              // (its pump's recording read in the background)
    } else { g_sgHold = false; g_sgPumpM = 0.0f; g_sgPumpW = 0.0f; }
    bool cc = IsCcCell(c->kind);
    if (cc) {
        Cc_Tick(c, now);                                     // its body swinging, the steam, the old cell springing out
        for (int i = 0; i < 3; ++i) Audio_Ready(CcAudio(i)); // (its reload's recordings read in the background)
    }
    bool bc = IsBcShell(c->kind);
    if (bc) {
        Bc_Tick(c, now);                                     // its bar springing out of its channel
        for (int i = 0; i < 2; ++i) Audio_Ready(BcAudio(i)); // (its reload's recordings read in the background)
    }
    bool rl = IsRlDrum(c->kind);
    if (rl) Rl_Tick(c, now);                                 // its drum coming off its axle, its rockets turning round
    bool catchy = cc || bc || rl || smg;                     // caught anywhere near its place, lining itself up as it comes (the
                                                             // SMG's clip too: lowering it square into its channel was fiddly)
    // B: eject (the SMG: its latch; the shotgun: rolls its barrel assembly over and back; the concussion rifle: breaks
    // it open and shut)
    if (eB.pressed && c->init && Holster_GunOut()) {
        if (smg) Smg_B(c, now);
        else if (sg) Sg_B(c);
        else if (cc) Cc_B(c, now);
        else if (bc) Bc_B(c, now);
        else if (rl) Rl_B(c, now);
        else if (c->in) Eject(c); else Buzz(1, 500, 0.012);
    }
    if (smg && g_hcState == HC_NONE && Holster_GunOut() && Smg_LatchHand(c)) return;   // your free hand shutting its latch
    if (sg && g_hcState == HC_NONE && Holster_GunOut() && Sg_HandleHand(c)) return;    // ...the shotgun's barrel assembly
    if (cc && g_hcState == HC_NONE && Holster_GunOut() && Cc_BodyHand(c)) return;      // ...the concussion rifle's body

    Hand& fh = g_hand[0];
    // a light tick as the free hand reaches your chest while the gun needs a cell
    {
        static bool wasIn = false;
        bool in = fh.grip.valid && g_hcState == HC_NONE && InPouch(fh.grip.pos);
        if (in && !wasIn && (!c->in || c->rounds == 0)) Buzz(0, 450, 0.01);
        wasIn = in;
    }
    // squeeze at the chest: take a cell
    if (g_hcState == HC_NONE) {
        g_catchAlign = 0.0f;
        bool wants = !c->in || c->rounds < c->clip;          // a full cell in the gun: that squeeze is something else
        if (eLGrip.pressed && wants && fh.grip.valid && !g_twoHanded && !Module_Busy() && !Grenade_Busy(0) && !BlHandle_Busy() && InPouch(fh.grip.pos) &&
            (!BraceSqueezeAt(fh.grip.pos) || (sg && Sg_BlocksBrace()) || (cc && Cc_BlocksBrace()))) {   // (the shotgun rolled open,
                                                                                                       //  the concussion rifle broken open:
                                                                                                       //  no brace to mistake it for)
            int total = AmmoTotal(c->weapon);
            int reserve = total - (c->in ? c->rounds : 0);
            if (reserve > 0) {
                g_hcState = HC_HELD; g_hcKind = c->kind; g_hcK = 0.0f;
                Snd(g_cfg.sndGrab);
                Buzz(0, 2600, 0.03);
                static int logs = 0; if (logs++ < 6) Log("Physical reload: %s taken (%d shots in reserve)", ItemName(c->kind), reserve);
            } else {
                Snd(g_cfg.sndNoMag);
                Buzz(0, 700, 0.02); BuzzLater(0, 0.09, 700, 0.02);
            }
        }
        return;
    }

    // holsters: the gun is on your body - the cell stays in your hand until you draw it again
    if (!Holster_GunOut()) {
        g_catchAlign = 0.0f;
        if (!eLGrip.down) {
            if (fh.grip.valid && InPouch(fh.grip.pos)) { g_hcState = HC_NONE; g_hcFreeT = now; Buzz(0, 900, 0.012); }   // put back
            else DropHandCell();
            return;
        }
        float kk = g_hcK;
        if (!(kk > 0.0f)) { WeaponCfg* hw = GetWeaponCfg(g_weaponName); kk = hw->scale * g_gameDS * (TrMagOf(c->kind) && hw->socket ? hw->sockS : 1.0f); }
        V3 hO, hF, hR, hU;
        if (kk > 0.0f && HandItemPose(c->kind, kk, hO, hF, hR, hU)) { g_hcState = HC_HELD; g_hcK = kk; g_hcO = hO; g_hcF = hF; g_hcR = hR; g_hcU = hU; }
        return;
    }
    // holding a cell: bring it to the well on the gun's left and push it in
    V3 sO, sF, sR, sU; float k;
    if (!SeatPose(c->kind, sO, sF, sR, sU, k)) return;
    V3 hO, hF, hR, hU;
    if (!HandItemPose(c->kind, k, hO, hF, hR, hU)) { DropHandCell(); return; }
    float sgX = 0.0f;                                        // the shotgun: where along its window the shell goes in
    if (sg) {                                                // (its window is open along its length: wherever you push
        V3 back = SgSlot(kSgSlots - 1);                      //  it in, from the window's end to its front shell's place)
        float span = (kSgSlot0[0] - back.x) * k;
        float a = dot(sub(hO, sO), sR);                      // (the seat's R is the gun's forward)
        a = a < 0.0f ? 0.0f : a > span ? span : a;
        sO = add(sO, mul(sR, a));
        sgX = back.x + a / k;
    }
    bool round = IsRound(c->kind);
    const TrMag* tm = TrMagOf(c->kind);
    const float* mid = cc ? kCcCellMid : rl ? kRlDrumMid : smg ? kSmgClipMid : kBcShellMid;   // (a concussion cell, a bowcaster bar, a rocket
    auto catchDir = [&](V3 a) {                              //  drum: caught by its middle, coming to its place - a cell from
        if (rl) return dot(a, sF) < 0.5f && dot(a, sU) < 0.5f;   //  behind or above, a bar from anywhere but under the gun, a
        return cc ? (dot(a, sF) > -0.8f && dot(a, sU) < 0.6f) : dot(a, sU) < 0.5f;   //  drum from in front, above or the side -
    };                                                       //  not from the gun behind it nor the cradle under it)
    // feed axis: a cell goes into the well sideways (the gun's right), a round down the tube (its nose), a
    // Trandoshan magazine up into the gun from below (the top of its box first) - the SMG's clip down into its
    // channel on top
    V3 tipH, tipS, A, hA; float S;
    if (round) {
        tipH = add(hO, mul(hF, kRoundNose * k)); tipS = add(sO, mul(sF, kRoundNose * k));
        A = sF; hA = hF; S = kRoundStroke * k;
    } else if (tm) {
        tipH = CellPoint(hO, hF, hR, hU, k, tm->tip[0], tm->tip[1], tm->tip[2]);
        tipS = CellPoint(sO, sF, sR, sU, k, tm->tip[0], tm->tip[1], tm->tip[2]);
        A = mul(sU, tm->feed); hA = mul(hU, tm->feed); S = tm->stroke * k;   // (up into the gun, or down onto it)
        if (sg) { A = mul(sF, -1.0f); hA = mul(hF, -1.0f); }           // (a shotgun shell: into the window, bottom first)
        if (catchy) {                                                    // a concussion cell or bowcaster bar: caught anywhere near
            tipH = CellPoint(hO, hF, hR, hU, k, mid[0], mid[1], mid[2]);                        // its place (a cell from behind
            tipS = CellPoint(sO, sF, sR, sU, k, mid[0], mid[1], mid[2]);                        // or above - with the gun broken
            if (g_hcState == HC_ENGAGED && g_catchFeedS > 0.0f) {        // open you hold it barrel down, its seat up),
                A = norm(add(add(mul(sF, g_catchFeedL[0]), mul(sR, g_catchFeedL[1])), mul(sU, g_catchFeedL[2])));   // any way round (it turns
                S = g_catchFeedS;                                                                            //  into place), it rides
            } else {                                                                                      //  in along the line it
                V3 d = sub(tipS, tipH); float dl = len(d);                                                //  was caught on
                A = dl > 1e-4f ? mul(d, 1.0f / dl) : sF; S = dl;
            }
            hA = A;
        }
    } else {
        float tipY = kCellTipY[c->kind & 1];
        const float* cc = kCellCentre[c->kind & 1];
        tipH = CellPoint(hO, hF, hR, hU, k, cc[0], tipY, cc[2]);
        tipS = CellPoint(sO, sF, sR, sU, k, cc[0], tipY, cc[2]);
        A = sR; hA = hR; S = kCellStroke * k;
    }
    V3 entry = sub(tipS, mul(A, S));
    V3 v = sub(tipH, entry);
    float along = dot(v, A), perp = len(sub(v, mul(A, along)));
    float cosA = dot(hA, A);
    auto catchFrom = [&]() {                                    // (a concussion cell seating from where it's drawn on its way in:
        float d = g_hcDepth < -0.05f * ws ? -0.05f * ws : g_hcDepth > S ? S : g_hcDepth;   //  it slides the rest of the way)
        V3 o = mul(A, d - S);
        g_catchSlide = v3(dot(o, sF), dot(o, sR), dot(o, sU)); g_catchSlideT0 = now;
    };

    if (!eLGrip.down) {                                      // let go
        if (g_hcState == HC_ENGAGED && (catchy || g_hcDepth > -0.02f * ws)) { if (sg) Sg_SeatShell(c, now, sgX); else { if (catchy) catchFrom(); Seat(c); } }
                                                                                    // (a caught concussion cell or bar: always)
        else if (fh.grip.valid && InPouch(fh.grip.pos)) { g_hcState = HC_NONE; g_hcFreeT = now; Buzz(0, 900, 0.012); }   // put back
        else DropHandCell();
        return;
    }
    // the shotgun: after a shell has gone in, the next one only once it's been lifted out of the window
    if (sg && !g_sgClear && (along < -0.015f * ws || perp > 0.06f * ws)) g_sgClear = true;
    if (c->in && !sg) {                                      // the gun already has one: no way in
        g_hcState = HC_HELD;
    } else if (g_hcState == HC_HELD) {
        bool lined = round ? (cosA > cosf(38.0f * kDeg) && perp < 0.045f * ws && along > -0.05f * ws && along < S + 0.02f * ws)
                   : sg    ? (perp < 0.045f * ws && along > -0.045f * ws && along < S + 0.02f * ws)  // (any way round: it turns in)
                   : catchy ? (S < (smg ? 0.10f : 0.08f) * ws && catchDir(A))   // (within 8 cm - a cell not from straight in front of
                                                                     //  its seat or under the gun, a bar not from under it; the
                                                                     //  SMG's clip within 10 cm, not from under the gun)
                   : tm    ? (cosA > cosf(40.0f * kDeg) && dot(hF, sF) > 0.3f && perp < 0.05f * ws && along > -0.05f * ws && along < S + 0.06f * ws)
                           : (cosA > cosf(40.0f * kDeg) && dot(hF, sF) > 0.0f && perp < 0.045f * ws && along > -0.05f * ws && along < S + 0.06f * ws);
        static bool bumped = false;                          // the SMG: its latch shut over the channel - the clip bumps it
        bool sgMid = sg && SgCanApart() && (c->rollDur > 0.0f || (c->roll > 0.5f && c->roll < kSgOpen - 4.0f));   // (shut, its
                                                                                                                  //  window's on its left; rolled
                                                                                                                  //  open, on top - not between)
        if (smg && lined && c->latch < 45.0f && SmgCanApart()) {
            if (!bumped) {
                bumped = true;
                Snd(g_cfg.sndDry); Buzz(0, 600, 0.03); BuzzLater(0, 0.08, 600, 0.03);
                static int logs = 0;
                if (logs++ < 6) Log("Physical reload: the SMG's latch is shut over its channel - B opens it");
            }
            lined = false;
        } else if (cc && lined && CcCanApart() && (c->roll < kCcOpen - 6.0f || c->rollDur > 0.0f)) {   // the concussion rifle
            if (!bumped) {                                                                              // shut over its seat
                bumped = true;
                Snd(g_cfg.sndDry); Buzz(0, 600, 0.03); BuzzLater(0, 0.08, 600, 0.03);
                static int logs = 0;
                if (logs++ < 6) Log("Physical reload: the concussion rifle is shut over its cell's seat - B breaks it open");
            }
            lined = false;
        } else if (sg && lined && (sgMid || c->rounds >= c->clip)) {    // the shotgun rolling (its window moving), or its tube full
            if (!bumped) {
                bumped = true;
                Snd(g_cfg.sndDry); Buzz(0, 600, 0.03); BuzzLater(0, 0.08, 600, 0.03);
                static int logs = 0;
                if (logs++ < 6) Log(sgMid ? "Physical reload: the shotgun is rolling - the shell goes in once it's shut or right over" : "Physical reload: the shotgun is full");
            }
            lined = false;
        } else if (!lined) bumped = false;
        if (sg && !g_sgClear) lined = false;
        if (lined) {
            g_hcState = HC_ENGAGED; g_hcSnapT = now; g_hcDepth = along;
            if (catchy) { g_catchFeedL[0] = dot(A, sF); g_catchFeedL[1] = dot(A, sR); g_catchFeedL[2] = dot(A, sU); g_catchFeedS = S > 0.01f * ws ? S : 0.01f * ws; }
            if (cc) CcSound(kCcSndSlide, false);                 // (its whole recording plays as it seats)
            else if (!bc && !rl) Snd(round ? g_cfg.sndRoundEngage : tm ? SndOr(tm->sEngage, g_cfg.sndEngage) : g_cfg.sndEngage);   // (a bar, a drum:
                                                                                                                         //  its clack
                                                                                                                         //  as it seats)
            if (tm) { Buzz(0, 2000, 0.02); Buzz(1, 1200, 0.015); BuzzLater(0, 0.06, 900, 0.02); }   // the belt catching in the gun
            else { Buzz(0, 1400, 0.015); Buzz(1, 900, 0.012); }
        }
    } else {                                                 // engaged: rides on the well's axis
        float off = catchy ? len(sub(tipS, tipH)) : 0.0f;      // (a concussion cell or bar: how far it is from its place - it
                                                               //  comes away 12 cm out, 4 cm further than it's caught)
        if (catchy ? off > (smg ? 0.14f : 0.12f) * ws : (perp > 0.07f * ws || along < -0.07f * ws || (!sg && cosA < cosf(65.0f * kDeg)))) {
            g_hcState = HC_HELD; Buzz(0, 600, 0.01);
        } else {
            g_hcDepth = along > S ? S : along;
            if (along >= S - (round ? 0.008f : sg ? 0.004f : catchy ? 0.012f : 0.006f) * ws || (catchy && off < 0.015f * ws)) {
                if (sg) Sg_SeatShell(c, now, sgX); else { if (catchy) catchFrom(); Seat(c); }
                return;
            }
        }
    }
    // a concussion cell or bowcaster bar near its place (the way it's caught, the gun empty - the concussion rifle broken
    // open) turns in your hand to line up with it - from 18 cm out, square by 8 cm, where it's caught
    if (catchy) {
        float tgt = 1.0f;
        if (g_hcState != HC_ENGAGED) {
            bool open = (!cc || !CcCanApart() || (c->roll >= kCcOpen - 6.0f && c->rollDur <= 0.0f)) &&
                        (!smg || !SmgCanApart() || c->latch >= 45.0f);   // (the SMG: its latch up)
            float u = (0.18f * ws - len(sub(tipS, tipH))) / (0.10f * ws);
            u = u < 0.0f ? 0.0f : u > 1.0f ? 1.0f : u;
            tgt = (!c->in && open && catchDir(A)) ? u * u * (3.0f - 2.0f * u) : 0.0f;
        }
        float step = dtp * (tgt > g_catchAlign ? 10.0f : 4.0f);   // (never faster than a tenth of a second for the whole turn)
        g_catchAlign = tgt > g_catchAlign ? (g_catchAlign + step > tgt ? tgt : g_catchAlign + step) : (g_catchAlign - step < tgt ? tgt : g_catchAlign - step);
    }
    // remember where it's drawn (for dropping it)
    g_hcK = k;
    if (catchy) {                                            // (a concussion cell or bar: turned about its middle, which rides
        V3 F = hF, R = hR, U = hU;                           //  in along the line it was caught on)
        TurnToward(F, R, U, sF, sR, sU, g_catchAlign);
        V3 M = tipH;
        if (g_hcState == HC_ENGAGED) { float d = g_hcDepth < -0.05f * ws ? -0.05f * ws : g_hcDepth; M = sub(tipS, mul(A, S - d)); }
        g_hcF = F; g_hcR = R; g_hcU = U;
        g_hcO = sub(M, mul(add(add(mul(F, mid[0]), mul(R, -mid[1])), mul(U, mid[2])), k));
    } else if (g_hcState == HC_ENGAGED) {
        float d = g_hcDepth < -0.05f * ws ? -0.05f * ws : g_hcDepth;
        V3 aO = sub(sO, mul(A, S - d));
        float b = (float)((now - g_hcSnapT) / 0.06); if (b > 1.0f) b = 1.0f;   // a quick snap onto the axis
        g_hcO = add(mul(hO, 1.0f - b), mul(aO, b));
        V3 F = add(mul(hF, 1.0f - b), mul(sF, b)), R = add(mul(hR, 1.0f - b), mul(sR, b));
        if (len(F) < 0.2f || len(R) < 0.2f) { F = sF; R = sR; }
        F = norm(F); R = norm(sub(R, mul(F, dot(R, F))));
        g_hcF = F; g_hcR = R; g_hcU = cross(F, R);
    } else { g_hcO = hO; g_hcF = hF; g_hcR = hR; g_hcU = hU; }
}

// The gun model's own cell is left out while yours isn't in it.
// Returns the mesh filter mode for the gun's draw (main.cpp): 1 the DC-17m's cell, a Trandoshan gun's own mode -
// and the bare DC-17 core (physical attachments, its barrel off): 6, or 7 without its cell as well.
static bool BareCoreDrawn();
static bool SmgDrawnApart(CellRec* c);
int Motion_HideGunMag()
{
    int f = 0;
    CellRec* c = CurCell();
    if (c && c->init && IsSgShell(c->kind))                    // the shotgun: without its slide (and painted shells) - its
        return SgDrawnApart(c) ? (c->roll > 0.3f || c->rollDur > 0.0f ? 16 : 14) : 0;   // receiver alone while rolled over
    if (c && c->init && IsCcCell(c->kind)) {                   // the concussion rifle: its grip alone while broken open (its
        if (CcDrawnApart(c) && (c->roll > 0.3f || c->rollDur > 0.0f)) return 19;     // body and cell drawn apart); shut,
        return (!c->in && RCVR_CcCutOK()) ? 18 : 0;            // without its cell while that's out
    }
    if (c && c->init && IsBcShell(c->kind))                    // the bowcaster: without its bar while that's out - or twisting
        return (RCVR_BcCutOK() && (!c->in || c->popAt > 0.0 || BcSliding())) ? 22 : 0;   // out of its channel, or sliding home
    if (c && c->init && IsRlDrum(c->kind))                     // the rocket launcher: without its drum, which is drawn apart
        return (RCVR_RlCutOK() && (!c->in || (Holster_GunOut() && RlMesh()))) ? 24 : 0;   // (on your body with its drum in, or its
                                                               //  model not at hand to draw the drum with: as its model has it)
    if (c && c->init && IsSmgClip(c->kind)) {                  // the SMG: its latch and clip drawn apart - or, if they
        if (SmgDrawnApart(c)) return 8;                         // can't be, its own latch, and no clip while it's out
        return (!c->in && RCVR_SmgCutOK()) ? 11 : 0;
    }
    if (c && c->init && !c->in && !IsRound(c->kind)) {          // (the launcher has no built-in round)
        const TrMag* t = TrMagOf(c->kind);
        f = t ? t->hide : 1;
    }
    if (BareCoreDrawn()) return f == 1 ? 7 : 6;
    if (BlHandleDrawnApart(c)) return f == 1 ? 29 : 28;
    return f;
}
static const float* Reload_HoldCurl() { const TrMag* t = g_hcState != HC_NONE ? TrMagOf(g_hcKind) : nullptr; return t ? t->curl : nullptr; }

// Power cells to draw: the one in your hand (or on its way into the well) and the dropped ones.
// ---- every gun's own ammo display (counter_data.h): the game's first-person guns each have one, worked by the panners
// the game slides every frame (UHelmet::UpdateWeaponAmmo: Ammunition.PannerDigit1/10/100, PannerCharge, PannerClip).
// The LS-150's orange digits, the SMG's three digits on its side, the shotgun's on its barrel assembly, the concussion
// rifle's in the windows of its gauge plate, the bowcaster's green digits, its strip of charge and the charged shot's
// gauge along its magazine bar, the DC-15s's charge bar. The guns in your hand are the third-person models, which have
// them painted on (fixed) or not at all, so each display is drawn on the gun where the game's own is, with the game's own
// digits (read from its texture package) and the offsets the game just set. One on a moving part moves with it.
static const CtrGun* CounterGun(const WeaponCfg* w)
{
    for (int i = 0; i < kNumCtrGuns; ++i) if (strstr(w->name, kCtrGuns[i].match)) return &kCtrGuns[i];
    return nullptr;
}
// The gun has its own display, its digits could be read, and its model is drawn the way the display's places assume:
// with a socket fit (the Trandoshan and Wookiee guns), or x forward and z up (the DC-15s). If not, it keeps RCVR's panel.
static bool CounterGunDrawn(const WeaponCfg* w)
{
    const CtrGun* cg = CounterGun(w);
    if (!cg || !CtrTris(cg) || !(w->socket || (w->mf == 0 && w->mu == 4))) return false;   // (the repeater's: once read)
    return !(cg->tex && Hands_CounterTexFailed(kCtrTexName[cg->tex]));
}
static const int kOffPannerClip = 0x350;            // Ammunition.PannerClip (between PannerCharge and PannerDigit1)
// The offsets the game set on the ammo's panners, by channel (hundreds, tens, ones, charge, clip); where the ammo has
// no panner for a channel, the digits are worked out the game's way and the bars left out.
static void CounterOffsets(void* ammo, float off[5], bool have[5])
{
    int n = *(int*)((uint8_t*)ammo + kOffAmmoAmount);
    if (n < 0) n = 0; if (n > 999) n = 999;
    int dig[3] = { n / 100, (n / 10) % 10, n % 10 };
    const int offs[5] = { kOffPanner[0], kOffPanner[1], kOffPanner[2], kOffPanner[3], kOffPannerClip };
    for (int c = 0; c < 5; ++c) {
        void* pan = *(void**)((uint8_t*)ammo + offs[c]);
        have[c] = true;
        if (pan && ObjIs(pan, "TexPanner")) off[c] = *(float*)((uint8_t*)pan + kOffPanU);
        else if (c < 3) off[c] = (dig[c] + 2) / 11.0f;
        else { have[c] = false; off[c] = 0.0f; }
    }
}
// One gun's display into the draw list, its corners in the world. hand 1: the gun in your hand; 0: the left pistol.
static int BuildCounter(const CtrGun* cg, int hand, const float off[5], const bool have[5], CtrDraw& d)
{
    WeaponCfg* w = GetWeaponCfg(g_weaponName);
    SmgFrame g;
    if (!GunWorldHand(w, hand, g.F, g.R, g.U, g.O)) return 0;
    g.k = w->scale * g_gameDS; g.s = w->socket ? w->sockS : 1.0f;
    g.t[0] = w->socket ? w->sockT[0] : 0.0f; g.t[1] = w->socket ? -w->sockT[1] : 0.0f; g.t[2] = w->socket ? w->sockT[2] : 0.0f;
    if (!(g.k > 0.0f && g.s > 0.0f)) return 0;
    CellRec* c = hand == 1 ? CurCell() : nullptr;
    float sgRoll = (c && SgDrawnApart(c)) ? c->roll : 0.0f;                 // the shotgun's barrel assembly, rolled over
    float ccOpen = (c && CcDrawnApart(c)) ? c->roll : 0.0f;                 // the concussion rifle's body, broken open
    bool bcBar = true;                                                        // the bowcaster's bar: in its channel, still
    if (c && c->init && IsBcShell(c->kind)) bcBar = c->in && c->popAt <= 0.0 && !BcSliding();
    d.texName = cg->tex ? kCtrTexName[cg->tex] : nullptr; d.n = 0;
    const int maxV = (int)(sizeof(d.p) / sizeof(d.p[0]));
    const CtrTri* tris = CtrTris(cg);
    if (!tris) return 0;
    for (int i = 0; i < cg->n; ++i) {
        const CtrTri& t = tris[i];
        if (!have[t.ch] || (t.part == 3 && !bcBar) || d.n + 3 > maxV) continue;
        for (int j = 0; j < 3; ++j) {
            const float* p = t.p[j];
            V3 q = t.part == 1 ? SgPt(g, sgRoll, p[0], p[1], p[2]) : t.part == 2 ? CcBodyPt(g, ccOpen, p[0], p[1], p[2]) : SmgPt(g, p[0], p[1], p[2]);
            d.p[d.n][0] = q.x; d.p[d.n][1] = q.y; d.p[d.n][2] = q.z;
            d.uv[d.n][0] = t.uv[j][0] + off[t.ch]; d.uv[d.n][1] = t.uv[j][1];
            ++d.n;
        }
    }
    return d.n >= 3 ? 1 : 0;
}
int Motion_GunCounters(CtrDraw* out, int max)
{
    if (!g_cfg.ammoCounter || max <= 0 || !Motion_Active() || VR_InScreenMode() || g_scriptedNow) return 0;
    bool weaponFresh = g_weaponActor && GetTickCount() - g_weaponSeenMs < 300;
    if (!weaponFresh || strncmp(g_weaponName, "3P.", 3) != 0) return 0;
    WeaponCfg* w = GetWeaponCfg(g_weaponName);
    if (!CounterGunDrawn(w)) return 0;
    const CtrGun* cg = CounterGun(w);
    if (!w->haveBox || IsBadReadPtr((uint8_t*)g_weaponActor + kOffAmmoType, 4)) return 0;
    void* ammo = *(void**)((uint8_t*)g_weaponActor + kOffAmmoType);
    if (!ObjIs(ammo, "Ammo")) return 0;
    float off[5]; bool have[5];
    CounterOffsets(ammo, off, have);
    static const CtrGun* logged = nullptr;
    if (logged != cg) {
        logged = cg;
        Log("Ammo counter: the %s's own display (%s), on the gun in your hand", cg->name, cg->tex ? kCtrTexName[cg->tex] : "the DC-17m's digits");
    }
    int n = 0;
    if (Holster_GunOut() && n < max) n += BuildCounter(cg, 1, off, have, out[n]);
    if (DualActive() && n < max) {                                        // the left pistol: its own battery
        float offL[5]; bool haveL[5];
        memcpy(offL, off, sizeof(offL)); memcpy(haveL, have, sizeof(haveL));
        float fill = g_leftCharge >= 0.0f ? g_leftCharge / AmmoMax(ammo) : 1.0f;
        offL[3] = -0.5f * (1.0f - (fill < 0.0f ? 0.0f : fill > 1.0f ? 1.0f : fill)); haveL[3] = true;
        n += BuildCounter(cg, 0, offL, haveL, out[n]);
    }
    return n;
}

int Motion_MagDraws(MagDraw* out, int max)
{
    if (!Motion_Active() || VR_InScreenMode() || max <= 0) return 0;
    int n = 0;
    auto put = [&](int kind, V3 O, V3 F, V3 R, V3 U, float k, float fill) {
        if (n >= max) return;
        MagDraw& m = out[n++];
        m.kind = kind; m.k = k; m.fill = fill;
        m.o[0] = O.x; m.o[1] = O.y; m.o[2] = O.z; m.F[0] = F.x; m.F[1] = F.y; m.F[2] = F.z;
        m.R[0] = R.x; m.R[1] = R.y; m.R[2] = R.z; m.U[0] = U.x; m.U[1] = U.y; m.U[2] = U.z;
    };
    if (g_hcState != HC_NONE && g_hcK > 0.0f && !HolsterDrawn(g_hcKind)) put(g_hcKind, g_hcO, g_hcF, g_hcR, g_hcU, g_hcK, 1.0f);
    {   // the anti-armour round in the launcher (the gun model has none of its own) - wherever the launcher is
        V3 O, F, R, U; float k; bool separate = false;
        if (Module_RoundPose(separate, O, F, R, U, k)) put(2, O, F, R, U, k, 1.0f);
        else if (!separate) {
            CellRec* c = CurCell();
            if (c && c->init && c->in && IsRound(c->kind) && Holster_GunOut() && SeatPose(c->kind, O, F, R, U, k)) put(c->kind, O, F, R, U, k, 1.0f);
        }
    }
    {   // the shotgun's shells in its window (the ones painted there are left out of its draw), rolled over with it; the
        // last one in slides forward along the tube from the window's end
        CellRec* c = CurCell();
        SmgFrame g;
        if (c && SgDrawnApart(c) && SmgGunFrame(g)) {
            V3 L2, U2; SgRollAxes(g, c->roll, L2, U2);
            int nt = SgTube(c);
            double age = NowSec() - c->loadT;
            for (int i = 0; i < nt; ++i) {
                V3 q = SgSlot(i);
                if (i == nt - 1 && age >= 0.0 && age < 0.16) {     // (from where it went in)
                    float e = (float)(age / 0.16); e = e * (2.0f - e);
                    V3 b = SgSlot(kSgSlots - 1);
                    float t = (c->loadX - b.x) / (kSgSlot0[0] - b.x);
                    V3 a = add(b, mul(sub(SgSlot(0), b), t < 0.0f ? 0.0f : t > 1.0f ? 1.0f : t));
                    q = add(a, mul(sub(q, a), e));
                }
                put(c->kind, SgPt(g, c->roll, q.x, q.y, q.z), L2, g.F, U2, g.k * g.s, 1.0f);
            }
        }
    }
    for (int i = 0; i < g_numLoose; ++i) { const Loose& L = g_loose[i]; if (!HolsterDrawn(L.kind)) put(L.kind, L.o, L.F, L.R, L.U, L.k, L.fill); }   // (last: the
                                                                                                                                         //  first to go if too many)
    return n;
}

// ======================================================================== holsters
// Into-the-Radius style: your guns are on your body. The gun hand's grip holds a gun: squeeze it at a holster
// to take that gun; let go (or squeeze again, in toggle mode) and it flies back to its holster.
//   gun-hand hip: DC-15s pistol        gun-hand shoulder: DC-17m (in the mode you used last)
//   other shoulder: a picked-up weapon other hip: the second pistol (dual pistols, once the DC-15s is out)
// The game still has one weapon out at a time. Taking a different gun asks the game to switch to it (the
// player's SwitchWeapon) and, with Fast weapon swap, ends its put-away and draw animations straight away
// (the weapon's own AnimEnd), so the gun is live within a frame or two. With an empty hand the game's weapon
// sits in its holster and the trigger does nothing. Weapons that don't go in a holster (the bacta tool,
// turrets, hand signals) are left to the game, in your hand as before.
enum { SL_HIP, SL_RIFLE, SL_BACK, SL_LHIP, SL_N };
static const char* const kSlotName[SL_N] = { "hip", "shoulder", "back", "other hip" };
struct HSlot { void* weapon; int group; void* sm; void* def; float defDS; char cfg[64]; };
static HSlot  g_slots[SL_N];
static int    g_lastRifleGroup = 1;                // DC-17m mode last used: 1 blaster, 2 sniper, 3 anti-armour
static int    g_lastModGroup = 2;                  // ...of its modules (2 sniper, 3 anti-armour)
static bool   g_rHold = true;                      // the gun hand holds the game's weapon
static void*  g_rWant = nullptr;                   // the gun we asked the game for (in your hand once it's out)
static DWORD  g_rWantMs = 0;
static void*  g_ffTarget = nullptr;                // fast swap: finish this switch's animations at once
static DWORD  g_ffUntil = 0;
static int    g_reqGroup = 0;                      // group still to get the game to switch to (0 = nothing pending)
static DWORD  g_reqNextMs = 0;                     // next time to (re)ask
static double g_hsActT[2] = { -10.0, -10.0 };      // last grab / let-go, per hand
static int    g_inSlot[2] = { -1, -1 };            // holster each hand is in (-1 = none)
static float  g_hsYaw = 0.0f;                      // tracking-space yaw of your body (what the holsters hang from)
static bool   g_hsYawInit = false;
static float  g_hsYaw0 = 1e9f;                     // recentre basis it was set up for
static float  g_hsHead = 0.0f;                     // (v161) ...your head's own yaw there, as of the last update
static float  g_hsBack = 0.0f;                     // (v161) how far g_hsYaw has lately turned after your head - which your body may
                                                   // not have done (a look at your shoulder): signed, fading (HsBackStep)
static bool   g_offHeld = false;                   // (v161) hold mode: the gun in your gun hand was taken off your back by your
                                                   // other hand, whose grip keeps it until the gun hand's own takes over
static void*  g_pkWant = nullptr;                  // (v161) a gun just picked up, on its way into your hand: the game is asked to
static int    g_pkGroup = 0;                       // switch to it (the gun you hold stays in your hand until it has)
static DWORD  g_pkUntil = 0, g_pkNext = 0;
static bool   g_pkEmpty = false;                   // (v163) ...into an empty gun hand, as soon as that hand can take it
static void*  g_pkPawn = nullptr;                  // ...whose inventory the scans have been watching, in which level,
static int    g_pkLevel = -1, g_pkSteady = 0;      // and for how many scans (a level's start or a savegame isn't a pickup)
struct HRet { void* weapon; double t0; V3 P, F, R, U; bool sounded; };
static HRet   g_ret[2];                            // a gun flying back to its holster: [1] gun hand, [0] left pistol
static const double kRetDur = 0.20;

struct HOffs { int inv, group, att, pawnWeapon, sm, ds; bool ok; };
static HOffs* HO()
{
    static HOffs o = {}; static bool tried = false;
    if (tried) return o.ok ? &o : nullptr;
    tried = true;
    auto look = [](const char* c, const char* n) { int v = UE2_PropOffsetIn(c, n); return (v >= 0x28 && v < 0x2000) ? v : -1; };
    o.inv = look("Actor", "Inventory"); o.group = look("Inventory", "InventoryGroup"); o.att = look("Inventory", "AttachmentClass");
    o.pawnWeapon = look("Pawn", "Weapon"); o.sm = look("Actor", "StaticMesh"); o.ds = look("Actor", "DrawScale");
    o.ok = o.inv > 0 && o.group > 0 && o.att > 0 && o.pawnWeapon > 0 && o.sm > 0;
    Log(o.ok ? "Holsters: inventory +0x%X, group +0x%X, attachment class +0x%X, pawn weapon +0x%X, mesh +0x%X"
             : "Holsters: inventory fields not found (+0x%X +0x%X +0x%X +0x%X +0x%X) - holsters off", o.inv, o.group, o.att, o.pawnWeapon, o.sm);
    return o.ok ? &o : nullptr;
}
static int SlotOfGroup(int g) { return g == 4 ? SL_HIP : (g >= 1 && g <= 3) ? SL_RIFLE : g == 5 ? SL_BACK : -1; }
static int GroupOf(void* inv)
{
    HOffs* o = HO();
    if (!o || !inv || IsBadReadPtr((uint8_t*)inv + o->group, 1)) return -1;
    return *((uint8_t*)inv + o->group);
}
static void* PawnWeapon()
{
    HOffs* o = HO(); void* pawn = g_viewActor;
    if (!o || !pawn || IsBadReadPtr((uint8_t*)pawn + o->pawnWeapon, 4)) return nullptr;
    void* w = *(void**)((uint8_t*)pawn + o->pawnWeapon);
    return (w && !((uintptr_t)w & 3) && !IsBadReadPtr(w, 0x300)) ? w : nullptr;
}
// Not on its way into the holster (the game's DownWeapon state).
static bool WeaponSettled(void* w)
{
    const char* st = w ? UE2_StateName(w) : nullptr;
    return !st || _stricmp(st, "DownWeapon") != 0;
}
// In a state that refuses a weapon switch (the knife swing, a grenade throw): ask again once it's over.
static bool RefusesSwitch(void* w)
{
    const char* st = w ? UE2_StateName(w) : nullptr;
    return st && (_stricmp(st, "Melee") == 0 || _stricmp(st, "GrenadeThrow") == 0);
}
static bool RequestSwitch(int group)
{
    struct { uint8_t f; uint8_t pad[31]; } p = {}; p.f = (uint8_t)group;
    return g_lastPC && UE2_CallFunction(g_lastPC, "SwitchWeapon", &p);
}
static bool WeaponHasAmmo(void* w)
{
    struct { int ret; uint8_t pad[32]; } p = {};
    if (!UE2_CallFunction(w, "HasAmmo", &p)) return true;          // can't tell: let the game decide
    return p.ret != 0;
}
// The weapons you carry, by holster. Inventory is a list (Actor.Inventory); a weapon's InventoryGroup is the
// game's own grouping (1-3 DC-17m modes, 4 pistol, 5 picked-up weapon) and its AttachmentClass's defaults
// hold the third-person model the holster shows.
static void* InvWeaponOfGroup(int g)
{
    HOffs* o = HO(); void* pawn = g_viewActor;
    if (!o || !pawn || IsBadReadPtr((uint8_t*)pawn + o->inv, 4)) return nullptr;
    void* inv = *(void**)((uint8_t*)pawn + o->inv);
    for (int n = 0; inv && n < 64; ++n) {
        if (IsBadReadPtr(inv, 0x300)) break;
        if (*(void**)((uint8_t*)inv + o->att) && *((uint8_t*)inv + o->group) == g) return inv;
        inv = *(void**)((uint8_t*)inv + o->inv);
    }
    return nullptr;
}
// (v161) A gun you pick up. The game puts it in your inventory and leaves the gun you hold in your hand (the logs of
// v147 to v158 show it every time: it never switches to a gun picked up). On a flat screen the new gun shows on the HUD;
// in VR it went onto your back, behind you, without a sign - and the next one of another kind takes its place, the
// first dropping at your feet (the game's rule: one such gun at a time; a Geonosian elite's beam - its own class,
// EliteBeamEnemy - is said to change places with the one you carry every time). To someone who doesn't know of the
// holster on his back, that is "I can't pick the guns up - they just drop back to the floor". So (PickupToHand) a gun
// picked up with a gun in your hand comes into your hand: the game is asked to switch to it, as its own weapon keys
// would, and once it has, the gun you held is on your body. Let go of it and you see where it lives: it flies over
// your other shoulder. Told from a level starting or a savegame loading (which fill the holsters too) by the same
// commando's inventory having been watched for a couple of seconds first.
// (v162) With an empty gun hand it comes into that hand as well. A player's video shows why: both times he went for a
// gun on the floor his gun hand was empty as he pressed X - held out open to the gun, his own gun let go of for it the
// first time - and v161, as it was, would only have put it on his back with a clack. (The video shows the game's swap
// too, twice: in one frame the beam on the floor is gone and another - the one he carried - falls from chest height.)
// So it's taken off your back for you, the way that hand's own squeeze
// there takes it (Grab - and the weapon spawner). In hold mode it stays in your open hand until you squeeze the grip
// (nothing lets go of a gun but the grip's release); from then on that grip holds it like any other gun. Only with the
// setting off, or that hand busy with something else, does it go onto your back, with the holster's clack and a tick
// in both hands.
// (v163) Two ways that still left it on your back, both with a gun you had picked up before as the game's weapon (which it
// stays when you let go of it): the game drops that one and may have the new one out at once - out for the game, but on
// your back for you, not in your hand - and for a moment none of your guns is out while the new one's model is made. The
// first is taken into your hand like any other now; in the second it's tried again for a second and a half (g_pkEmpty).
static bool HolstersVisible();
static bool Grab(int s);
static bool PickupHandFree() { return g_rHold || (Holster_On() && !Grenade_Busy(1) && !Scav_HandBusy(1)); }
static bool PickupSteady(void* pawn, int level, void*& forPawn, int& forLevel, int& steady)
{
    if (!pawn || pawn != forPawn || level != forLevel) { forPawn = pawn; forLevel = level; steady = 0; return false; }
    if (steady < 100000) ++steady;
    return steady >= 8;                                          // (scans: 2 s)
}
// Whether it comes into your gun hand: asked for, the holsters in use, that hand free for it (a gun in it to change
// for this one, or empty and not busy with something else) with no gun on its way there, and shots in it (the game
// holds no empty gun).
static bool PickupToHand(bool setting, bool holsters, bool handFree, bool wanted, bool hasAmmo, int group)
{
    return setting && holsters && handFree && !wanted && hasAmmo && group == 5;
}
static void Pickup_Got(void* nw, const HSlot& was)
{
    char cn[64] = "?"; UE2_ClassName(nw, cn, sizeof(cn));
    const int ammo = AmmoTotal(nw);
    char swap[128] = "";
    if (was.weapon) snprintf(swap, sizeof(swap), " - in place of the %s you carried, which the game drops at your feet (one such gun at a time)", was.cfg + 3);
    static int logs = 0;
    void* pw = PawnWeapon();
    if (g_rWant == nw || g_spawnWant == nw || (pw == nw && g_rHold)) {   // the weapon spawner's (it puts it in your hand
                                                                 // itself), or in your hand already
        if (logs++ < 40) Log("Pickup: %s (%d shots) is yours%s", cn, ammo, swap);
        return;
    }
    const bool hasAmmo = WeaponHasAmmo(nw);
    const char* sh = g_cfg.leftHanded ? "right" : "left";
    // (an empty gun hand is free for it while a gun of yours is the game's weapon - not a hand signal or the bacta - and
    // it holds no grenade or droid)
    const bool handFree = PickupHandFree();
    const bool waits = !handFree && !Grenade_Busy(1) && !Scav_HandBusy(1);   // (empty, and none of your guns out just now)
    if (waits && PickupToHand(g_cfg.pickupToHand, HolstersVisible(), true, g_rWant != nullptr, hasAmmo, GroupOf(nw))) {
        g_pkWant = nw; g_pkEmpty = true; g_pkUntil = GetTickCount() + 1500;
        if (logs++ < 40) Log("Pickup: %s (%d shots) is yours%s - your gun hand is empty: it's put in it as soon as a gun of yours is out", cn, ammo, swap);
        return;
    }
    if (PickupToHand(g_cfg.pickupToHand, HolstersVisible(), handFree, g_rWant != nullptr, hasAmmo, GroupOf(nw))) {
        if (!g_rHold) {                                          // (v162) an empty gun hand: taken off your back into it
            if (Grab(SL_BACK)) {
                if (logs++ < 40) Log("Pickup: %s (%d shots) is yours%s - your gun hand was empty: it's put in that hand (Picked-up gun "
                                     "to your hand)%s; let go of it and it goes onto your back, over your %s shoulder", cn, ammo, swap,
                                     g_cfg.gripMode == 1 ? "" : ", where it stays unsqueezed until the grip takes hold of it", sh);
                return;
            }
        } else {
            DWORD ms = GetTickCount();
            g_pkWant = nw; g_pkEmpty = false; g_pkGroup = 5; g_pkUntil = ms + 4000; g_pkNext = ms + 250;   // (a moment for the game's own pick-up to end)
            if (logs++ < 40) Log("Pickup: %s (%d shots) is yours%s - it comes into your hand (Picked-up gun to your hand); let go of it "
                                 "and it goes onto your back, over your %s shoulder", cn, ammo, swap, sh);
            return;
        }
    }
    Snd(g_cfg.sndHolster);
    Buzz(1, 1500, 0.03); Buzz(0, 1500, 0.03);
    if (logs++ < 40) Log("Pickup: %s (%d shots) is yours%s - it's on your back, over your %s shoulder (%s): an empty gun hand's "
                         "squeeze there takes it", cn, ammo, swap, sh,
                         !hasAmmo ? "it's empty: the game won't hold it" : !g_cfg.pickupToHand ? "Picked-up gun to your hand is off" :
                         g_rWant ? "a gun was on its way into your hand" : !HolstersVisible() ? "the holsters weren't showing just then" :
                         "your empty gun hand couldn't take it just then: it held something else");
}
static struct HRet g_reviveRet = {};
static void*  g_reviveWeapon = nullptr;            // CTInventory.BactaHealer (InventoryGroup 10)
static void*  g_reviveSM     = nullptr;            // CloneWeapons.BactaHealer StaticMesh
static void*  g_reviveDef    = nullptr;            // BactaHealerAttachment DefaultObject (skins)
static float  g_reviveDefDS  = 1.0f;
static bool   g_reviveHeld   = false;              // gun hand manually holding the bacta revive tool
static bool   g_reviveInSlot = false;              // gun hand hovering near the back-of-hip revive holster
static bool   g_reviveJustGrabbed = false;         // prevents toggle-grip from dropping on the grab frame
static bool   Revive_On()
{
    return g_cfg.reviveHolster && g_cfg.holsters && g_cfg.hands && g_cfg.thirdPersonWeapon &&
           Motion_Active() && !VR_InScreenMode() && !g_scriptedNow && !g_calib && g_reviveSM != nullptr && UE2_IsLive(g_reviveSM);
}
static bool   Revive_Holding() { return Revive_On() && g_reviveHeld; }
static bool   Revive_GameWeaponActive()
{
    return g_weaponActor && GetTickCount() - g_weaponSeenMs < 400 &&
           (GroupOf(g_weaponActor) == 10 || strstr(g_weaponName, "BactaHealer") != nullptr);
}
static float  ReviveScale() { return (0.22f * g_cfg.worldScale / 28.5f) * g_cfg.gunSize; }
static bool   ReviveSlotFrame(V3& P, V3& F, V3& R, V3& U)
{
    Pose H;
    if (!g_hsYawInit || !HeadPose(H)) return false;
    float c = cosf(g_hsYaw), sn = sinf(g_hsYaw);
    V3 fwd = v3(c, sn, 0), right = v3(-sn, c, 0), up = v3(0, 0, 1);
    float side = g_cfg.leftHanded ? -1.0f : 1.0f;
    P = add(H.pos, add(add(mul(fwd, -g_cfg.holsterReviveBack), mul(right, side * g_cfg.holsterReviveSide)), mul(up, -g_cfg.holsterReviveDown)));
    F = norm(add(mul(up, -0.85f), mul(fwd, -0.52f)));
    U = norm(add(mul(fwd, -0.85f), mul(up, 0.52f)));
    R = cross(U, F);
    return true;
}
static void   RevivePoseFromFrame(V3 Pt, V3 Ft, V3 Ut, FVector& loc, FRotator& rot)
{
    const float k = ReviveScale();
    V3 Pw = ToWorldPos(Pt), Fw = ToWorldDir(Ft), Uw = ToWorldDir(Ut);
    // BactaHealer grip sits near (x=0, y=0, z=+5); paddles point along +X.
    V3 O = add(sub(Pw, mul(Uw, 5.0f * k)), mul(Fw, 2.0f * k));
    loc.X = O.x; loc.Y = O.y; loc.Z = O.z;
    rot = RotFromAxes(Fw, Uw);
}

static void ScanInventory()
{
    HOffs* o = HO();
    HSlot old[SL_N]; memcpy(old, g_slots, sizeof(old));
    memset(g_slots, 0, sizeof(g_slots));
    void* pawn = g_viewActor;
    if (!o || !pawn || IsBadReadPtr((uint8_t*)pawn + o->inv, 4)) { g_pkSteady = 0; g_pkPawn = nullptr; return; }
    void* inv = *(void**)((uint8_t*)pawn + o->inv);
    for (int n = 0; inv && n < 64; ++n) {
        if (IsBadReadPtr(inv, 0x300)) break;
        void* next = *(void**)((uint8_t*)inv + o->inv);
        void* att = *(void**)((uint8_t*)inv + o->att);
        int g = *((uint8_t*)inv + o->group), s = SlotOfGroup(g);
        if (att && s >= 0) {
            HSlot& sl = g_slots[s];
            if (!sl.weapon || (s == SL_RIFLE && g == g_lastRifleGroup && sl.group != g_lastRifleGroup)) { sl.weapon = inv; sl.group = g; }
        } else if (att && (g == 10 || (UE2_ObjName(inv) && strstr(UE2_ObjName(inv), "BactaHealer")))) {
            g_reviveWeapon = inv;
            void* def = UE2_DefaultObject(att);
            g_reviveDef = def;
            g_reviveSM = (def && !IsBadReadPtr((uint8_t*)def + o->sm, 4)) ? *(void**)((uint8_t*)def + o->sm) : nullptr;
            int ds2 = UE2_DrawScaleOffset(); if (ds2 < 0x28 || ds2 > 0x1000) ds2 = o->ds;
            g_reviveDefDS = (def && ds2 > 0 && !IsBadReadPtr((uint8_t*)def + ds2, 4)) ? *(float*)((uint8_t*)def + ds2) : 1.0f;
            if (!(g_reviveDefDS > 0.001f && g_reviveDefDS < 100.0f)) g_reviveDefDS = 1.0f;
        }
        inv = next;
    }
    if (g_reviveWeapon && !g_reviveSM) {
        static bool triedFind = false;
        if (!triedFind) {
            triedFind = true;
            g_reviveSM = UE2_FindStaticMesh("BactaHealer", "weapons.CloneWeapons.BactaHealer");
        }
    }
    {
        static bool loggedRevive = false;
        if (g_reviveSM && !loggedRevive) {
            loggedRevive = true;
            Log("Revive holster: BactaHealer ready (back of hip)");
        }
    }
    int ds = UE2_DrawScaleOffset();                    // (found by experiment when the held gun is first drawn)
    if (ds < 0x28 || ds > 0x1000) ds = o->ds;
    for (int s = 0; s < SL_N; ++s) {
        HSlot& sl = g_slots[s];
        if (!sl.weapon) continue;
        void* att = *(void**)((uint8_t*)sl.weapon + o->att);
        const char* an = UE2_ObjName(att);
        void* def = UE2_DefaultObject(att);
        sl.def = def;
        sl.sm = (def && !IsBadReadPtr((uint8_t*)def + o->sm, 4)) ? *(void**)((uint8_t*)def + o->sm) : nullptr;
        sl.defDS = (def && ds > 0 && !IsBadReadPtr((uint8_t*)def + ds, 4)) ? *(float*)((uint8_t*)def + ds) : 1.0f;
        if (!(sl.defDS > 0.001f && sl.defDS < 100.0f)) sl.defDS = 1.0f;
        snprintf(sl.cfg, sizeof(sl.cfg), "3P.%s", an ? an : "?");
    }
    if (g_cfg.dualPistols && g_slots[SL_HIP].weapon) g_slots[SL_LHIP] = g_slots[SL_HIP];   // the second pistol
    Module_Scan();
    static int logs = 0;
    for (int s = 0; s < SL_N; ++s)
        if (old[s].weapon != g_slots[s].weapon && logs < 40) {
            ++logs;
            Log("Holsters: %s - %s%s", kSlotName[s], g_slots[s].weapon ? g_slots[s].cfg + 3 : "empty",
                g_slots[s].weapon && !g_slots[s].sm ? " (no model to show)" : "");
        }
    // (v161) a gun on your back that wasn't there a scan ago, in an inventory watched for a while: picked up
    if (PickupSteady(pawn, g_levelGen, g_pkPawn, g_pkLevel, g_pkSteady) && g_slots[SL_BACK].weapon && g_slots[SL_BACK].weapon != old[SL_BACK].weapon)
        Pickup_Got(g_slots[SL_BACK].weapon, old[SL_BACK]);
}

// ---- where the holsters are: hung from your body, which follows your head's yaw loosely (you can look
// over a shoulder without the holsters swinging round with you)
static bool HeadPose(Pose& H)
{
    vr::TrackedDevicePose_t hp = VR_Poses()[vr::k_unTrackedDeviceIndex_Hmd];
    if (!hp.bPoseIsValid) return false;
    H = ToPose(hp.mDeviceToAbsoluteTracking);
    return true;
}
static float WrapPi(float a) { while (a > kPi) a -= 2 * kPi; while (a < -kPi) a += 2 * kPi; return a; }
// (v161) The holsters' yaw follows your head: 40 degrees of it at once, the rest at 25 degrees a second. That's right when
// you turn round - and wrong when you only look at your shoulder to find the gun on it: the holsters turn away after your
// head, the one you look at round behind your neck, and your hand at your real shoulder is out of its reach (worked out
// for a head on a neck and a hand laid on the shoulder: a look of 70 degrees puts it 21 to 25 cm from that hand, for a
// reach of 20). Which of the two it was can't be told from the headset. So how far the yaw has lately turned after your
// head is kept (g_hsBack: signed, fading over kHsBackFade seconds - by then it's taken as a turn of your body), and a
// squeeze that finds no holster as the body is taken to face is tried again for every way it may still face (HsYawSpan,
// NearestSlot's wide pass).
static const float kHsBackFade = 15.0f;
static float HsBackStep(float back, float turned, float dt)
{
    const float lim = 80.0f * kDeg;
    back += turned;
    back = back > lim ? lim : back < -lim ? -lim : back;
    return back * expf(-(dt > 0.0f ? dt : 0.0f) / kHsBackFade);
}
static void UpdateHolsterYaw(float dt, const Pose& H)
{
    float yaw0, pos0[3]; VR_RecenterBasis(yaw0, pos0);
    if (yaw0 != g_hsYaw0) { g_hsYaw0 = yaw0; g_hsYawInit = false; }   // recentred: start again
    V3 f = v3(H.F.x, H.F.y, 0.0f);
    if (len(f) < 0.3f) f = v3(H.U.x, H.U.y, 0.0f);          // looking straight down: the top of the head points forward
    if (len(f) < 0.1f) return;
    float hy = atan2f(f.y, f.x);
    g_hsHead = hy;
    if (!g_hsYawInit) { g_hsYaw = hy; g_hsYawInit = true; g_hsBack = 0.0f; return; }
    const float was = g_hsYaw;
    float d = WrapPi(hy - g_hsYaw), lim = 40.0f * kDeg;
    if (d > lim) g_hsYaw += d - lim; else if (d < -lim) g_hsYaw += d + lim;
    if (g_inSlot[0] < 0 && g_inSlot[1] < 0) {                // don't pull a holster away from a hand reaching into it
        d = WrapPi(hy - g_hsYaw);
        float step = 25.0f * kDeg * dt;
        if (fabsf(d) > 8.0f * kDeg) g_hsYaw += d > step ? step : d < -step ? -step : d;
    }
    g_hsYaw = WrapPi(g_hsYaw);
    g_hsBack = HsBackStep(g_hsBack, WrapPi(g_hsYaw - was), dt);
}
// A holster's grab point (where the gun's handle is) for a body facing `yaw` (tracking space). The holsters hang from
// your headset, and your eyes swing round your neck as your head turns (kHsNeck in front of the point it turns about, as
// the attachments' and the grenades' frame has it): that swing is taken out (v161), so a turn of your head alone leaves
// them where they are. With your head the way your body faces, the point is where it always was.
static const float kHsNeck = 0.08f;
static V3 SlotPointAt(int s, const Pose& H, float yaw)
{
    float c = cosf(yaw), sn = sinf(yaw);
    V3 fwd = v3(c, sn, 0), right = v3(-sn, c, 0), up = v3(0, 0, 1);
    V3 base = add(H.pos, mul(sub(fwd, v3(cosf(g_hsHead), sinf(g_hsHead), 0)), kHsNeck));
    float side = g_cfg.leftHanded ? -1.0f : 1.0f;            // the gun hand's side
    if (s == SL_HIP || s == SL_LHIP) {
        float sd = s == SL_HIP ? side : -side;
        return add(base, add(add(mul(fwd, g_cfg.holsterHipFwd), mul(right, sd * g_cfg.holsterHipSide)), mul(up, -g_cfg.holsterHipDown)));
    }
    float sd = s == SL_RIFLE ? side : -side;
    return add(base, add(add(mul(fwd, -g_cfg.holsterShBack), mul(right, sd * g_cfg.holsterShSide)), mul(up, -g_cfg.holsterShDown)));
}
// ...and the gun's axes there (barrel F, right R, top U), as your body is taken to face.
static bool SlotFrame(int s, V3& P, V3& F, V3& R, V3& U)
{
    Pose H;
    if (!g_hsYawInit || !HeadPose(H)) return false;
    float c = cosf(g_hsYaw), sn = sinf(g_hsYaw);
    V3 fwd = v3(c, sn, 0), right = v3(-sn, c, 0), up = v3(0, 0, 1);
    float side = g_cfg.leftHanded ? -1.0f : 1.0f;            // the gun hand's side
    P = SlotPointAt(s, H, g_hsYaw);
    if (s == SL_HIP || s == SL_LHIP) {
        F = norm(add(mul(up, -1.0f), mul(fwd, 0.20f)));      // barrel down the thigh, a little forward
        U = norm(sub(fwd, mul(F, dot(fwd, F))));             // sights forward, grip back: ready to draw
    } else {
        float sd = s == SL_RIFLE ? side : -side;
        F = norm(add(add(mul(up, -0.85f), mul(right, -sd * 0.45f)), mul(fwd, -0.10f)));   // muzzle down across your back
        V3 back = mul(fwd, -1.0f);
        U = norm(sub(back, mul(F, dot(back, F))));           // top of the gun away from your back
    }
    R = cross(U, F);
    return true;
}
static float SlotRadius(int s) { return g_cfg.holsterRadius * ((s == SL_RIFLE || s == SL_BACK) ? 1.25f : 1.0f); }
// (v161) The ways your body may face just now, as offsets from g_hsYaw (lo <= 0 <= hi): back to where it faced before
// the yaw turned after your head (g_hsBack), and on to where your head faces (it may have turned with it already).
static void HsYawSpan(float& lo, float& hi)
{
    const float d = WrapPi(g_hsHead - g_hsYaw), a = -g_hsBack;
    lo = fminf(0.0f, fminf(a, d)); hi = fmaxf(0.0f, fmaxf(a, d));
}
// How near p is to holster s (metres), as your body is taken to face - `wide`: at the nearest it comes for any of those
// ways. (A shoulder's other ways only for a hand at the shoulder's own height, within kHsWideUp: they pass in front of
// your chest and your face after a turn of your body, and what's there - the grenades 13 cm and more below a shoulder's
// holster, a droid on your face - is not to be a gun's.)
static const float kHsWideUp = 0.10f;
static bool SlotDist(int s, V3 p, bool wide, float& out)
{
    Pose H;
    if (!g_hsYawInit || !HeadPose(H)) return false;
    const V3 P0 = SlotPointAt(s, H, g_hsYaw);
    float best = len(sub(p, P0));
    if (wide && (s == SL_HIP || s == SL_LHIP || fabsf(p.z - P0.z) <= kHsWideUp)) {
        float lo, hi; HsYawSpan(lo, hi);
        int n = (int)ceilf((hi - lo) / (7.5f * kDeg));
        if (n > 24) n = 24;
        for (int k = 0; k <= n && n > 0; ++k) {
            float d = len(sub(p, SlotPointAt(s, H, g_hsYaw + lo + (hi - lo) * (float)k / (float)n)));
            if (d < best) best = d;
        }
    }
    out = best;
    return true;
}
// The holster p is in (-1: none). `wide` (v161, an empty gun hand's squeeze that found none): for any way your body may
// face just now (HsYawSpan) - the hip and the other shoulder only: the gun hand's own shoulder is reached from behind,
// which finds it however the head is turned, and its other ways lie over the chest, where the grenades are.
static int NearestSlot(int hand, V3 p, bool wide = false, float* dist = nullptr)
{
    int best = -1; float bd = 1e9f;
    for (int s = 0; s < SL_N; ++s) {
        bool forThisHand = hand == 1 ? s != SL_LHIP : s == SL_LHIP;   // the other hand only draws the second pistol
        if (!forThisHand || (wide && s == SL_RIFLE)) continue;
        float d;
        if (!SlotDist(s, p, wide, d)) return -1;
        if (d < SlotRadius(s) && d < bd) { bd = d; best = s; }
    }
    if (dist) *dist = bd;
    return best;
}
// (v169) The hand as you see it: the middle of the glove's palm. (Its controller's own point can sit some cm from it.)
static bool GloveFrameT(int h, V3& P, V3& F, V3& T, V3& B);
static V3 PalmT(int h)
{
    V3 P, F, T, B;
    if (!GloveFrameT(h, P, F, T, B)) return g_hand[h].grip.pos;
    const float ms = g_cfg.handScale * Hands_UnitMetres() * HandDrawScale(h);
    return add(P, mul(add(add(mul(F, 6.6f), mul(T, 0.4f)), mul(B, -1.9f)), ms));   // (as HandGrenPose's palm)
}
// (v169) The holster a hand is in: by its controller's point as before, or else by its palm. The gun on a shoulder is out
// of sight, and squeezes missed it by a few cm (21 cm off with a reach of 20, in players' logs): the gun hand's reach there
// is 1.2 times as big. Both only from 10 cm below that spot up - lower down in front hang the grenades.
static int HandSlot(int hand, bool wide = false)
{
    const V3 p[2] = { g_hand[hand].grip.pos, PalmT(hand) };
    const int near0 = NearestSlot(hand, p[0], wide);
    Pose H;
    if (near0 >= 0 || !g_hsYawInit || !HeadPose(H)) return near0;
    int best = -1; float bd = 1e9f;
    for (int s = 0; s < SL_N; ++s) {
        const bool forThisHand = hand == 1 ? s != SL_LHIP : s == SL_LHIP;
        if (!forThisHand || (wide && s == SL_RIFLE)) continue;
        const bool shoulder = s == SL_RIFLE || s == SL_BACK;
        const float low = SlotPointAt(s, H, g_hsYaw).z - 0.10f;
        for (int k = 0; k < 2; ++k) {
            float d;
            if ((shoulder && p[k].z < low) || !SlotDist(s, p[k], wide, d)) continue;
            if (d < SlotRadius(s) * (shoulder ? 1.2f : 1.0f) && d < bd) { bd = d; best = s; }
        }
    }
    return best;
}
// (v161) Hold mode: whose grip keeps the gun in your gun hand. Taken off your back by your other hand (offHeld), that
// hand's grip keeps it until the gun hand's own takes over; from then on, and always otherwise, the gun hand's does.
// Says whether the gun goes back to its holster now. (Toggle mode: a squeeze of the gun hand's grip, as ever.)
static bool HoldLetsGo(bool& offHeld, bool toggle, bool rDown, bool rPressed, bool rReleased, bool lDown)
{
    if (toggle) { offHeld = false; return rPressed; }
    if (offHeld) {
        if (rDown) { offHeld = false; return false; }         // your gun hand has it now
        if (!lDown) { offHeld = false; return true; }         // neither hand holds on to it
        return false;
    }
    return rReleased;
}
// Where a gun shown at holster s is now: in the holster, or still on its way back from your hand.
static bool HolsterPose(int s, void* weapon, int hand, V3& P, V3& F, V3& R, V3& U)
{
    if (!SlotFrame(s, P, F, R, U)) return false;
    const HRet& r = g_ret[hand];
    if (r.weapon && r.weapon == weapon) {
        float t = (float)((NowSec() - r.t0) / kRetDur);
        if (t >= 0.0f && t < 1.0f) {
            float e = 1.0f - (1.0f - t) * (1.0f - t);         // ease out
            V3 f = add(mul(r.F, 1 - e), mul(F, e)), u = add(mul(r.U, 1 - e), mul(U, e));
            if (len(f) > 0.2f && len(u) > 0.2f) {
                P = add(mul(r.P, 1 - e), mul(P, e));
                F = norm(f);
                U = norm(sub(u, mul(F, dot(u, F))));
                R = cross(U, F);
            }
        }
    }
    return true;
}
// The gun's frame in your hand (tracking space): grip point and axes, with the weapon's calibration trims.
static bool GunTrackFrame(WeaponCfg* w, int hand, V3& P, V3& F, V3& R, V3& U)
{
    if (!GunFrameAxes(w, hand, true, F, R, U)) return false;
    if (!g_hand[hand].grip.valid) return false;
    P = g_hand[hand].grip.pos;
    return true;
}
// Draw pose of a gun whose handle is at tracking-space point Pt with axes Ft/Rt/Ut (k = world units per model unit).
static FRotator MeshRot(WeaponCfg* w, V3 Fw, V3 Uw)
{
    if (w->mf < 0 || w->mu < 0) return RotFromAxes(Fw, Uw);
    V3 b = AxisVec(w->mf), u = AxisVec(w->mu), c = cross(b, u), FxU = cross(Fw, Uw);
    V3 X = add(add(mul(Fw, b.x), mul(Uw, u.x)), mul(FxU, c.x));
    V3 Z = add(add(mul(Fw, b.z), mul(Uw, u.z)), mul(FxU, c.z));
    return RotFromAxes(X, Z);
}
static void AnchorPose(WeaponCfg* w, float k, V3 Pt, V3 Ft, V3 Rt, V3 Ut, FVector& loc, FRotator& rot)
{
    V3 P = ToWorldPos(Pt), F = ToWorldDir(Ft), R = ToWorldDir(Rt), U = ToWorldDir(Ut);
    float ax = w->gx, ay = w->gy, az = w->gz, hA, hU;
    if (GunHandle(w, hA, hU)) { ax += hA * k; az += hU * k; }
    V3 o = sub(P, add(add(mul(F, ax), mul(R, ay)), mul(U, az)));
    loc.X = o.x; loc.Y = o.y; loc.Z = o.z;
    rot = MeshRot(w, F, U);
    SocketShift(w, k, loc, rot);
}
// Size of a holstered gun's model (DrawScale), as it would be in your hand.
static float HolsterScale(WeaponCfg* w, float defDS)
{
    const float mul = GunMul(w);                       // (Gun size on top of its own)
    if (w->userSized) return w->base * mul * defDS;
    if (w->haveBox && w->mf >= 0 && ExactGrip(w) >= 0) return ExactGunK() * mul;
    if (w->haveBox && w->mf >= 0) {
        float ext = w->bmax[w->mf / 2] - w->bmin[w->mf / 2];
        if (ext > 0.5f) return ((ext * defDS < 40.0f ? 0.30f : 0.65f) * g_cfg.worldScale) / ext * mul;
    }
    return w->base * mul * defDS;
}
// The mesh filter for a holstered gun whose cell / magazine is out (0: none out): as Motion_HideGunMag.
static int CellOutFilter(void* weapon)
{
    for (int i = 0; i < g_numCells; ++i) {
        const CellRec& c = g_cells[i];
        if (c.weapon != weapon) continue;
        if (!c.init || c.in || IsRound(c.kind)) return 0;
        if (const TrMag* t = TrMagOf(c.kind)) return t->hide;
        return 1;
    }
    return 0;
}

// ---- state
static bool HolstersVisible()
{
    if (!g_cfg.holsters || !g_cfg.hands || !g_cfg.thirdPersonWeapon || !Motion_Active() || VR_InScreenMode() || g_scriptedNow || g_calib) return false;
    if (g_ctrlState[0] && !strstr(g_ctrlState, "Walking")) return false;     // turret, panel, healing...
    return HO() != nullptr;
}
static int CurSlot()
{
    if (!g_weaponActor || GetTickCount() - g_weaponSeenMs > 300 || strncmp(g_weaponName, "3P.", 3) != 0) return -1;
    return SlotOfGroup(GroupOf(g_weaponActor));
}
static bool Holster_On() { return HolstersVisible() && CurSlot() >= 0; }
static bool Holster_GunOut() { return !Holster_On() || (g_rHold && !g_rWant); }
static bool Holster_HandBusy(int hand)
{
    if (!g_cfg.holsters) return false;
    if (hand == 1 && (g_reviveHeld || g_reviveInSlot)) return true;
    if (hand == 0 && Module_Busy()) return true;
    if (Grenade_Busy(hand)) return true;
    if (NowSec() - g_hsActT[hand] < 0.35) return true;
    return g_inSlot[hand] >= 0 && (hand == 1 ? !Holster_GunOut() : !g_lHold);
}
static void Holster_Reset()
{
    memset(g_slots, 0, sizeof(g_slots));
    g_rHold = true; g_lHold = false; g_rWant = nullptr; g_ffTarget = nullptr; g_reqGroup = 0; g_reqNextMs = 0;
    g_ret[0].weapon = g_ret[1].weapon = nullptr;
    g_inSlot[0] = g_inSlot[1] = -1;
    g_lastRifleGroup = 1; g_lastModGroup = 2;
    g_offHeld = false; g_pkWant = nullptr; g_pkPawn = nullptr; g_pkSteady = 0;
    g_reviveWeapon = g_reviveSM = g_reviveDef = nullptr;
    g_reviveHeld = g_reviveUsing = g_reviveInSlot = g_reviveJustGrabbed = false;
    g_reviveRet.weapon = nullptr;
    Module_Reset();
}

// ---- grabbing and letting go
static int g_hsLogs = 0;
// Takes the gun at holster s into your gun hand (true), or says there's none to take (a double buzz; false).
static bool Grab(int s)
{
    double now = NowSec();
    HSlot& sl = g_slots[s];
    void* target = sl.weapon; int group = sl.group;
    if (!target) { Buzz(1, 400, 0.02); BuzzLater(1, 0.07, 400, 0.02); return false; }    // nothing hangs there
    void* pw = PawnWeapon(); if (!pw) pw = g_weaponActor;
    if (s == SL_RIFLE && target != pw && !WeaponHasAmmo(target)) {
        // That mode is empty: the DC-17m comes out as the blaster. The blaster empty too (the game won't hold an empty
        // weapon - it's what switched you to the pistol), it comes out with a module on it whose mode has ammo (the one
        // you used last first), so its attachments are still yours to swap.
        int order[3] = { 1, g_lastModGroup, g_lastModGroup == 2 ? 3 : 2 };
        for (int i = 0; i < 3; ++i) {
            void* w = InvWeaponOfGroup(order[i]);
            if (!w || !WeaponHasAmmo(w)) continue;
            if (order[i] != 1 && g_hsLogs++ < 40)
                Log("Holsters: shoulder - the DC-17m's blaster is empty: it comes out with its %s module on", order[i] == 2 ? "sniper" : "anti-armour");
            target = w; group = order[i];
            break;
        }
    }
    if (target != pw && !WeaponHasAmmo(target)) {
        Buzz(1, 400, 0.02); BuzzLater(1, 0.07, 400, 0.02);
        if (g_hsLogs++ < 40) Log("Holsters: %s - that gun is empty", kSlotName[s]);
        return false;
    }
    g_rHold = true; g_hsActT[1] = now; g_ret[1].weapon = nullptr;
    g_pkWant = nullptr;                                          // (a gun picked up a moment ago: this one instead)
    Snd(g_cfg.sndGrab);
    Buzz(1, 3999, 0.04);
    g_reqGroup = 0;
    if (target == pw && WeaponSettled(pw)) {                     // the gun you already have out: just take it
        g_rWant = nullptr;
        if (g_hsLogs++ < 40) Log("Holsters: took the gun from your %s", kSlotName[s]);
        return true;
    }
    DWORD ms = GetTickCount();
    g_rWant = target; g_rWantMs = ms;
    g_reqGroup = group; g_reqNextMs = 0;                          // the game tick keeps asking until the switch starts
    g_ffTarget = g_cfg.fastSwap ? target : nullptr; g_ffUntil = ms + 3000;
    if (target == pw) {
        // It is on its way into the holster (the game is switching away from it). Asking the game to switch to
        // the weapon it is putting away can leave that weapon stuck in its put-away state, so let that switch
        // finish first and then ask for this one.
        g_ffTarget = g_cfg.fastSwap ? (void*)1 : nullptr;          // (finish the current switch quickly too)
        if (g_hsLogs++ < 60) Log("Holsters: took the %s gun back while it was being put away - switching back once that's done", kSlotName[s]);
        return true;
    }
    if (RefusesSwitch(pw)) {                                      // mid knife swing / grenade throw: the game would refuse now
        if (g_hsLogs++ < 60) Log("Holsters: took the %s gun during a %s - it comes out as soon as that's done", kSlotName[s], UE2_StateName(pw));
        return true;
    }
    bool ok = RequestSwitch(group);
    g_reqNextMs = ms + 150;
    if (g_hsLogs++ < 60) Log("Holsters: took the %s gun (group %d) - %s", kSlotName[s], group, ok ? "the game is switching to it" : "SwitchWeapon NOT found");
    return true;
}
static void LetGo(int hand)
{
    double now = NowSec();
    WeaponCfg* w = GetWeaponCfg(g_weaponName);
    V3 P, F, R, U;
    bool drawn = hand == 1 ? (g_rHold && !g_rWant) : g_lHold;
    if (drawn && g_weaponActor && GunTrackFrame(w, hand, P, F, R, U)) {
        HRet& r = g_ret[hand];
        r.weapon = g_weaponActor; r.t0 = now; r.P = P; r.F = F; r.R = R; r.U = U; r.sounded = false;
    }
    if (hand == 1) { g_rHold = false; g_rWant = nullptr; g_reqGroup = 0; g_twoHanded = false; g_offHeld = false; g_pkWant = nullptr; }
    else g_lHold = false;
    g_hsActT[hand] = now;
    Buzz(hand, 1200, 0.015);
    if (g_hsLogs++ < 40) Log("Holsters: %s gun back in its holster", hand == 1 ? "gun hand's" : "second");
}

// (v161) For the log: an empty gun hand's squeeze that found no holster - how far it was from the nearest gun on your
// body, and how your head was turned ("the grab at my shoulder does nothing" can be read from it).
static void GrabMissLog(V3 p)
{
    static int logs = 0;
    if (logs >= 12) return;
    int best = -1; float bd = 1e9f;
    for (int s = SL_HIP; s <= SL_BACK; ++s) {
        float d;
        if (!g_slots[s].weapon || !SlotDist(s, p, false, d)) continue;
        if (d < bd) { bd = d; best = s; }
    }
    if (best < 0 || bd > 0.60f) return;                           // (nowhere near one: a squeeze for something else)
    ++logs;
    float lo, hi; HsYawSpan(lo, hi);
    Log("Holsters: your empty gun hand squeezed %.0f cm from the gun on your %s (its reach: %.0f cm) - nothing taken. Your head: "
        "%+.0f degrees from the way your body is taken to face (it may face %+.0f to %+.0f from there)",
        bd * 100.0f, kSlotName[best], SlotRadius(best) * 100.0f, WrapPi(g_hsHead - g_hsYaw) / kDeg, lo / kDeg, hi / kDeg);
}

static bool g_shCycleActive = false;       // currently timing a hold-grip at the gun-hand shoulder
static bool g_shCycleDone = false;         // already cycled during this hold at the shoulder
static double g_shCycleT0 = 0.0;           // when the hold at the shoulder began
static bool g_shCycleFromGrab = false;     // true if this grip press began empty-handed (grabbed SL_RIFLE)

static void Module_ClearBareAndHeld();
static bool CycleWeapon()
{
    // Cycle across carried ammo-having weapon groups: DC-17m modes (1,2,3), pistol (4), picked-up (5), plus any extra (6)
    void* pw = PawnWeapon(); if (!pw) pw = g_weaponActor;
    int curG = pw ? GroupOf(pw) : (g_weaponActor ? GroupOf(g_weaponActor) : -1);
    if (curG < 1 || curG > 6) curG = 0;
    int chosenG = 0; void* chosenW = nullptr;
    for (int step = 1; step <= 6; ++step) {
        int g = ((curG - 1 + step) % 6) + 1;
        if (curG == 0) g = step;
        if (g == curG) continue;
        void* w = InvWeaponOfGroup(g);
        if (!w || !WeaponHasAmmo(w)) continue;
        chosenG = g; chosenW = w;
        break;
    }
    if (!chosenW) {
        Buzz(1, 450, 0.03); BuzzLater(1, 0.07, 450, 0.03);
        if (g_hsLogs++ < 60) Log("Holsters: shoulder grip cycle - no other weapon with ammo");
        return false;
    }
    // Clear bare/kept attachment state so cycling always equips a usable firing weapon
    Module_ClearBareAndHeld();
    DWORD ms = GetTickCount();
    g_rHold = true; g_offHeld = false; g_rWant = chosenW; g_rWantMs = ms;
    g_reqGroup = chosenG; g_reqNextMs = 0;
    g_ffTarget = g_cfg.fastSwap ? chosenW : nullptr; g_ffUntil = ms + 3000;
    bool ok = !RefusesSwitch(pw) && RequestSwitch(chosenG);
    if (ok) g_reqNextMs = ms + 150;
    Snd(g_cfg.sndGrab);
    Buzz(1, 3999, 0.05); BuzzLater(1, 0.08, 2500, 0.04);
    static const char* const gName[7] = { "?", "DC-17m blaster", "DC-17m sniper", "DC-17m anti-armour", "DC-15s pistol", "secondary", "extra" };
    if (g_hsLogs++ < 80) Log("Holsters: shoulder grip cycle -> group %d (%s) [%s]", chosenG, (chosenG >= 1 && chosenG <= 6) ? gName[chosenG] : "?",
                             ok ? "SwitchWeapon" : (RefusesSwitch(pw) ? "queued" : "SwitchWeapon NOT found"));
    return true;
}

// Once per frame (input pump).
static void Holster_Input(float dt)
{
    Pose H;
    if (HeadPose(H)) UpdateHolsterYaw(dt, H);
    double now = NowSec();
    for (int h = 0; h < 2; ++h) {                                 // a gun reaching its holster: a soft clack
        HRet& r = g_ret[h];
        if (r.weapon && !r.sounded && now - r.t0 >= kRetDur) { r.sounded = true; Snd(g_cfg.sndHolster); Buzz(h, 1500, 0.015); }
        if (r.weapon && now - r.t0 > kRetDur + 0.5) r.weapon = nullptr;
    }
    if (g_reviveRet.weapon && !g_reviveRet.sounded && now - g_reviveRet.t0 >= kRetDur) {
        g_reviveRet.sounded = true; Snd(g_cfg.sndHolster); Buzz(1, 1500, 0.015);
    }
    if (g_reviveRet.weapon && now - g_reviveRet.t0 > kRetDur + 0.5) g_reviveRet.weapon = nullptr;
    if (!g_cfg.holsters) {
        g_rHold = true; g_lHold = false; g_rWant = nullptr; g_offHeld = false; g_pkWant = nullptr; g_inSlot[0] = g_inSlot[1] = -1;
        g_shCycleActive = g_shCycleDone = false;
        g_reviveHeld = g_reviveUsing = g_reviveInSlot = false;
        return;
    }
    if (!g_cfg.reviveHolster || VR_InScreenMode() || g_scriptedNow || Turret_Active()) {
        g_reviveHeld = g_reviveUsing = g_reviveInSlot = false;
    }
    bool toggle = g_cfg.gripMode == 1;
    // Manual hip-holstered revive tool release (kept active even when CTPlayer enters PlayerUsing during an active revive!)
    if (g_reviveHeld && !Menu_IsOpen()) {
        if (g_reviveJustGrabbed) {
            if (!eRGrip.down || !toggle) g_reviveJustGrabbed = false;
        } else if ((toggle ? eRGrip.pressed : eRGrip.released) && !Scav_HandBusy(1)) {
            Hand& rh = g_hand[1];
            if (rh.grip.valid && rh.aim.valid) {
                g_reviveRet.weapon = g_reviveSM; g_reviveRet.t0 = now;
                g_reviveRet.P = rh.grip.pos; g_reviveRet.F = rh.aim.F; g_reviveRet.R = rh.aim.R; g_reviveRet.U = rh.aim.U;
                g_reviveRet.sounded = false;
            }
            g_reviveHeld = false; g_reviveUsing = false; g_hsActT[1] = now;
            Buzz(1, 1200, 0.015);
            if (g_hsLogs++ < 60) Log("Revive holster: bacta revive tool returned to back of hip");
        }
        g_inSlot[0] = g_inSlot[1] = -1;
        g_shCycleActive = g_shCycleDone = false;
        return;
    }
    if (Menu_IsOpen() || !Holster_On()) {                         // the menu, a turret, the bacta tool...: leave things as they are
        g_inSlot[0] = g_inSlot[1] = -1;
        g_reviveInSlot = false;
        g_shCycleActive = g_shCycleDone = false;
        if (!DualMode()) g_lHold = false;
        return;
    }
    // ---- gun hand
    Hand& h = g_hand[1];
    int nearR = h.grip.valid ? HandSlot(1) : -1;     // ('near' is a Windows macro)
    // (v161) An empty hand that's in no holster's reach as your body is taken to face: in one's for any way your body
    // may face just now? (You looked at your shoulder, and the holsters turned after your head.) Its tick and its
    // squeeze go by that; what holds the holsters still for a reaching hand (g_inSlot) stays as it was.
    int reachR = nearR;
    if (reachR < 0 && !g_rHold && h.grip.valid) reachR = HandSlot(1, true);
    bool nearRev = false;
    float dRev = 1e9f, dSlot = 1e9f;
    if (Revive_On() && h.grip.valid) {
        V3 rP, rF, rR, rU;
        if (ReviveSlotFrame(rP, rF, rR, rU)) {
            dRev = len(sub(h.grip.pos, rP));
            nearRev = dRev < g_cfg.holsterRadius * 0.95f;
        }
        if (reachR >= 0 && g_slots[reachR].weapon) {
            V3 sP, sF, sR, sU;
            if (SlotFrame(reachR, sP, sF, sR, sU)) dSlot = len(sub(h.grip.pos, sP));
        }
    }
    // When empty-handed and near both SL_REVIVE and another occupied slot (e.g. SL_HIP), whichever is closer wins.
    bool revWins = nearRev && !g_rHold && !g_rWant && dRev < dSlot;
    if (revWins && !g_reviveInSlot) Buzz(1, 600, 0.012);
    g_reviveInSlot = revWins;
    if (revWins) { nearR = -1; reachR = -1; }
    static int lastReach = -1;
    if (!(g_rHold && !g_rWant) && reachR >= 0 && reachR != lastReach && g_slots[reachR].weapon) ReachTick(1);   // a gun here
    lastReach = reachR;
    g_inSlot[1] = nearR;
    // Right-shoulder hold-grip fallback to cycle equipped weapon / DC-17m mode (ShoulderGripCycle=1)
    bool cycleHeld = g_cfg.shoulderGripCycle && reachR == SL_RIFLE && eRGrip.down && !Grenade_Busy(1) && !Scav_HandBusy(1);
    if (!cycleHeld) {
        g_shCycleActive = false;
        g_shCycleDone = false;
        g_shCycleFromGrab = false;
    } else if (!g_shCycleDone) {
        if (!g_shCycleActive) {
            g_shCycleActive = true;
            g_shCycleT0 = now;
            g_shCycleFromGrab = !g_rHold;
        } else if (now - g_shCycleT0 >= (double)g_cfg.shoulderCycleHold) {
            g_shCycleDone = true;
            CycleWeapon();
        }
    }
    bool skipToggleDrop = toggle && g_cfg.shoulderGripCycle && reachR == SL_RIFLE && (eRGrip.pressed || g_shCycleDone);
    // ---- (v161) your other hand at the gun on your back: its squeeze there takes that gun out as well - into your gun
    // hand, in place of the one it holds. (A hand reaching over its own shoulder is what most take "grab it from your
    // shoulder" to mean.) After a cell, an attachment or a grenade under that hand: those took the squeeze already.
    bool offAtBack = false;
    {
        Hand& oh = g_hand[0];
        float dOff = 1e9f;
        bool at = g_cfg.backEitherHand && g_slots[SL_BACK].weapon && oh.grip.valid &&
                  SlotDist(SL_BACK, oh.grip.pos, false, dOff) && dOff < SlotRadius(SL_BACK);
        bool out = CurSlot() == SL_BACK && g_rHold && !g_rWant;      // it's in your hand already
        bool free = !g_lHold && !Reload_HoldsCell() && !Grenade_Busy(0) && !Module_Busy() && !Scav_HandBusy(0);
        offAtBack = at && !out && free;
        static bool was = false;
        if (offAtBack && !was) ReachTick(0);                  // a gun here
        was = offAtBack;
        if (offAtBack && eLGrip.pressed && !Grenade_Busy(1) && !Scav_HandBusy(1) && Grab(SL_BACK)) {
            g_offHeld = !toggle && !eRGrip.down;                     // (hold mode, the gun hand not squeezing: this hand's grip keeps it)
            g_hsActT[0] = now;
            Buzz(0, 2600, 0.03);
            static int logs = 0;
            if (logs++ < 12) Log("Holsters: your other hand took the gun off your back - it's in your gun hand%s",
                                 g_offHeld ? " for as long as that hand squeezes, until your gun hand's own grip takes it" : "");
        }
    }
    if (g_rHold) {
        if (toggle && g_cfg.shoulderGripCycle && reachR == SL_RIFLE && eRGrip.released && !g_shCycleDone && !Scav_HandBusy(1)) {
            LetGo(1);                                              // quick tap at shoulder in toggle mode still holsters normally
        } else if (!skipToggleDrop && HoldLetsGo(g_offHeld, toggle, eRGrip.down, eRGrip.pressed, eRGrip.released, eLGrip.down) && !Scav_HandBusy(1)) {
            LetGo(1);
        }
    } else if (eRGrip.pressed && revWins && !Grenade_Busy(1) && !Scav_HandBusy(1)) {
        g_reviveHeld = true; g_reviveJustGrabbed = toggle; g_reviveRet.weapon = nullptr; g_hsActT[1] = now;
        Snd(g_cfg.sndGrab);
        Buzz(1, 3999, 0.04);
        if (g_hsLogs++ < 60) Log("Revive holster: bacta revive tool taken from back of hip");
    } else if (eRGrip.pressed && !Grenade_Busy(1) && !Scav_HandBusy(1)) {
        if (reachR >= 0) {
            if (Grab(reachR) && nearR < 0) {
                static int logs = 0;
                if (logs++ < 8) Log("Holsters: (that gun was out of reach as your body is taken to face - your head %+.0f degrees from it; found "
                                    "for a body facing as it did before your head turned)", WrapPi(g_hsHead - g_hsYaw) / kDeg);
            }
        } else if (h.grip.valid) GrabMissLog(h.grip.pos);
    }
    if (g_rWant) {
        if (g_weaponActor == g_rWant && WeaponSettled(g_rWant)) {
            g_rWant = nullptr; g_reqGroup = 0;
            if (g_hsLogs++ < 60) Log("Holsters: '%s' is out", g_weaponName);
        } else if (GetTickCount() - g_rWantMs > 4000) {
            if (g_hsLogs++ < 40) Log("Holsters: the game didn't switch to that gun - back in its holster");
            g_rWant = nullptr; g_rHold = false; g_reqGroup = 0; g_offHeld = false;
            Buzz(1, 500, 0.03); BuzzLater(1, 0.08, 500, 0.03);
        }
    }
    // ---- other hand: the second pistol (dual pistols, DC-15s out)
    if (!DualMode() || !g_slots[SL_LHIP].weapon) { g_lHold = false; g_inSlot[0] = offAtBack ? SL_BACK : -1; return; }
    Hand& lh = g_hand[0];
    int nearL = lh.grip.valid ? HandSlot(0) : -1;
    if (!g_lHold && nearL >= 0 && nearL != g_inSlot[0]) ReachTick(0);
    g_inSlot[0] = nearL >= 0 ? nearL : (offAtBack ? SL_BACK : -1);
    if (g_lHold) { if (toggle ? eLGrip.pressed : eLGrip.released) LetGo(0); }
    else if (eLGrip.pressed && nearL >= 0 && !Reload_HoldsCell() && !Grenade_Busy(0) && !Module_Busy() && !Scav_HandBusy(0)) {
        g_lHold = true; g_hsActT[0] = now; g_ret[0].weapon = nullptr;
        Snd(g_cfg.sndGrab);
        Buzz(0, 3999, 0.035);
        if (g_hsLogs++ < 40) Log("Holsters: second pistol drawn");
    }
}

// (v161) For the log: X (use) pressed with a pickup under the game's crosshair (PlayerController.TargetType, TGT_Pickup),
// what you carried then, and what came of it - so a report of "I can't pick it up" can be read from the log.
static void PickupWatch(DWORD now)
{
    static DWORD seenTap = 0, checkAt = 0, pickSeen = 0;
    static void* backWas = nullptr; static int ammoWas = -1, logs = 0;
    void* pc = g_lastPC;
    if (pc && g_offTargetType > 0 && !IsBadReadPtr((uint8_t*)pc + g_offTargetType, 1) && *((uint8_t*)pc + g_offTargetType) == 6) {
        if (!pickSeen || now - pickSeen > 500) ReachTick(1);          // (v169) your gun hand points at something X picks up
        pickSeen = now | 1;
    }
    if (g_useTapMs != seenTap) {
        seenTap = g_useTapMs;
        if (pickSeen && now - pickSeen < 400 && logs < 30) {
            ++logs;
            char tc[64] = "";
            static int offTgt = -2;
            if (offTgt == -2) { offTgt = UE2_PropOffsetIn("Controller", "Target"); if (offTgt < 0x28 || offTgt > 0x2000) offTgt = -1; }
            if (offTgt > 0 && !IsBadReadPtr((uint8_t*)pc + offTgt, 4)) {
                void* t = *(void**)((uint8_t*)pc + offTgt);
                if (t && UE2_IsLive(t)) UE2_ClassName(t, tc, sizeof(tc));
            }
            const HSlot& b = g_slots[SL_BACK];
            char carried[96] = "nothing";
            if (b.weapon) snprintf(carried, sizeof(carried), "%s, %d shots", b.cfg + 3, AmmoTotal(b.weapon));
            Log("Use (X) with a pickup under the game's crosshair%s%s - on your back: %s; your gun hand: %s", tc[0] ? ": " : "", tc, carried,
                !Holster_On() ? "(holsters not in use just now)" : g_rHold ? (CurSlot() == SL_BACK ? "holds that gun" : "holds a gun") : "empty");
            checkAt = (now + 2500) | 1; backWas = b.weapon; ammoWas = AmmoTotal(b.weapon);
        }
    }
    if (checkAt && (int)(now - checkAt) >= 0) {
        checkAt = 0;
        void* b = g_slots[SL_BACK].weapon;
        if (b == backWas) {                                          // (another gun there: Pickup_Got said so)
            const int a = AmmoTotal(b);
            if (b && a > ammoWas) Log("Pickup: the gun on your back went from %d to %d shots (the same kind: the game takes its ammo)", ammoWas, a);
            else Log("Pickup: no other gun on your back since that press (ammo or a grenade - or the game didn't take it)");
        }
    }
}

// (v161) A gun just picked up, on its way into your hand (Pickup_Got): the game is asked to switch to it - again while
// the gun it has out won't let go (its own pick-up still playing, a knife swing) - and the gun you hold stays in your
// hand until it has. Off as soon as you let go of that gun or take another (LetGo, Grab). Every game tick.
static void Pickup_GameTick(DWORD now)
{
    if (!g_pkWant) return;
    if (g_pkEmpty) {                                               // (v163: for an empty gun hand - Pickup_Got)
        if (!UE2_IsLive(g_pkWant) || g_slots[SL_BACK].weapon != g_pkWant || g_rHold || g_rWant) { g_pkWant = nullptr; return; }
        if (PickupHandFree()) {
            const bool took = Grab(SL_BACK);
            g_pkWant = nullptr;
            static int logs = 0; if (took && logs++ < 10) Log("Pickup: it's put in your empty gun hand");
        } else if ((int)(now - g_pkUntil) >= 0) {
            g_pkWant = nullptr;
            Snd(g_cfg.sndHolster); Buzz(1, 1500, 0.03); Buzz(0, 1500, 0.03);
            static int logs = 0; if (logs++ < 10) Log("Pickup: no gun of yours came out for a second and a half - it's on your back (an empty gun hand's squeeze there takes it)");
        }
        return;
    }
    void* pw = PawnWeapon();
    if (pw == g_pkWant) {
        if (WeaponSettled(pw)) {
            g_pkWant = nullptr;
            Snd(g_cfg.sndGrab); Buzz(1, 3999, 0.04);
            static int logs = 0; if (logs++ < 20) Log("Pickup: it's in your hand");
        }
    } else if (!UE2_IsLive(g_pkWant) || g_slots[SL_BACK].weapon != g_pkWant || !g_rHold || g_rWant) g_pkWant = nullptr;
    else if ((int)(now - g_pkUntil) >= 0) {
        g_pkWant = nullptr;
        Snd(g_cfg.sndHolster); Buzz(1, 1500, 0.03); Buzz(0, 1500, 0.03);
        static int logs = 0; if (logs++ < 10) Log("Pickup: the game didn't switch to it - it's on your back (an empty gun hand's squeeze there takes it)");
    } else if ((int)(now - g_pkNext) >= 0 && pw && Holster_On() && WeaponSettled(pw) && !RefusesSwitch(pw)) {
        bool ok = RequestSwitch(g_pkGroup);                        // (Holster_On: a gun of yours is out - not a hand signal, the bacta)
        g_pkNext = now + 150;
        if (g_cfg.fastSwap) { g_ffTarget = g_pkWant; g_ffUntil = now + 3000; }
        static int logs = 0; if (logs++ < 6) Log("Pickup: asked the game for it (%s)", ok ? "SwitchWeapon" : "SwitchWeapon NOT found");
    }
}

// Every game tick: what you carry, and the fast swap.
static void Holster_GameTick()
{
    if (!g_cfg.holsters || !HO()) return;
    DWORD now = GetTickCount();
    static DWORD nextScan = 0;
    int g = (g_weaponActor && now - g_weaponSeenMs < 1000) ? GroupOf(g_weaponActor) : -1;
    if (g >= 1 && g <= 3 && g != g_lastRifleGroup) { g_lastRifleGroup = g; nextScan = 0; }
    if (g == 2 || g == 3) g_lastModGroup = g;
    if (now >= nextScan) { nextScan = now + 250; ScanInventory(); }
    PickupWatch(now);
    Pickup_GameTick(now);
    Module_GameTick();
    if (g_reqGroup && g_rWant) {
        // The switch hasn't started yet (we're waiting for the game's own switch, a knife swing or a grenade throw
        // to finish, or the game ignored the request): ask again once the weapon you have out will let go of it.
        void* pw = PawnWeapon();
        if (pw == g_rWant && WeaponSettled(pw)) g_reqGroup = 0;   // it's out
        else if (pw && pw != g_rWant && WeaponSettled(pw) && !RefusesSwitch(pw) && now >= g_reqNextMs) {
            bool ok = RequestSwitch(g_reqGroup);
            g_reqNextMs = now + 150;
            if (g_ffTarget == (void*)1 || (g_cfg.fastSwap && !g_ffTarget)) g_ffTarget = g_cfg.fastSwap ? g_rWant : nullptr;
            g_ffUntil = now + 3000;
            static int logs = 0;
            if (logs++ < 20) Log("Holsters: asked the game again for the gun you took (%s)", ok ? "SwitchWeapon" : "SwitchWeapon NOT found");
        }
    } else if (!g_rWant) g_reqGroup = 0;
    if (!g_ffTarget) return;
    if (now >= g_ffUntil || !g_cfg.fastSwap) { g_ffTarget = nullptr; return; }
    // The game's switch: the old weapon's DownWeapon state ends on AnimEnd (then the pawn changes weapon and
    // the new one starts its Active state, which ends on AnimEnd too). End both now instead of after the anims.
    void* pw = PawnWeapon();
    const char* st = pw ? UE2_StateName(pw) : nullptr;
    if (!pw || !st) return;
    struct { int ch; uint8_t pad[32]; } p = {};
    static int logs = 0;
    if (pw != g_ffTarget) {
        if (_stricmp(st, "DownWeapon") == 0) {
            bool ok = UE2_CallFunction(pw, "AnimEnd", &p);
            if (logs++ < 10) Log("Holsters: fast swap - put-away animation %s", ok ? "skipped" : "NOT skipped (AnimEnd not found)");
        } else if (_stricmp(st, "Melee") == 0 && g_reqGroup) {
            // a knife swing (your physical strike already landed its hit): end it so the gun you grabbed comes out now
            bool ok = UE2_CallFunction(pw, "AnimEnd", &p);
            if (logs++ < 10) Log("Holsters: fast swap - knife swing ended early for the draw (%s)", ok ? "ok" : "AnimEnd not found");
        }
    } else if (_stricmp(st, "Active") == 0) {
        bool ok = UE2_CallFunction(pw, "AnimEnd", &p);
        if (logs++ < 10) Log("Holsters: fast swap - draw animation %s", ok ? "skipped" : "NOT skipped (AnimEnd not found)");
    } else g_ffTarget = nullptr;                                 // out and ready
}

// The SMG in your hand has its latch and clip drawn apart (and the gun drawn without its own): all of them can be.
static bool SmgDrawnApart(CellRec* c)
{
    if (!c || !c->init || !IsSmgClip(c->kind) || !Holster_GunOut() || !SmgCanApart()) return false;
    SmgFrame g;
    return SmgGunFrame(g);
}
// What the canvas hook draws for the SMG (with the held gun's actor): its latch at its angle and its clip on the gun
// (slid forward by the shots fired) - the gun itself is drawn without its own (Motion_HideGunMag) - the clip in your
// free hand, and the ones you dropped.
static int Smg_Draws(HolsterDraw* out, int max)
{
    void* clipSM = SmgClipMesh();
    if (max <= 0 || !clipSM) return 0;
    int n = 0;
    auto put = [&](void* sm, void* skins, V3 O, V3 X, V3 Z, float scale, int filter) {
        if (n >= max || !sm) return;
        HolsterDraw& d = out[n++];
        d.sm = sm; d.skinsFrom = skins; d.loc.X = O.x; d.loc.Y = O.y; d.loc.Z = O.z; d.rot = RotFromAxes(X, Z); d.scale = scale; d.filter = filter;
    };
    CellRec* c = CurCell();
    SmgFrame g;
    if (SmgDrawnApart(c) && SmgGunFrame(g)) {
        V3 O, X, Z;
        SmgLatchPose(g, c->latch, O, X, Z);
        put(SmgGunMesh(), g_heldTPDef, O, X, Z, g.k * g.s, 10);
        if (c->in) {
            V3 P = SmgPt(g, kTrMags[c->kind - 3].seat[0] + SmgShift(c), kTrMags[c->kind - 3].seat[1], kTrMags[c->kind - 3].seat[2]);
            double age = NowSec() - g_catchSlideT0;             // (one let go of on its way in slides home)
            V3 sO, sF, sR, sU; float sk;
            if (age >= 0.0 && age < 0.1 && SeatPose(c->kind, sO, sF, sR, sU, sk)) {
                float r = 1.0f - (float)(age / 0.1); r *= r;
                P = add(P, mul(add(add(mul(sF, g_catchSlide.x), mul(sR, g_catchSlide.y)), mul(sU, g_catchSlide.z)), r));
            }
            put(clipSM, nullptr, P, g.F, g.U, g.k * g.s, 0);
        }
    }
    if (g_hcState != HC_NONE && IsSmgClip(g_hcKind) && g_hcK > 0.0f) put(clipSM, nullptr, g_hcO, g_hcF, g_hcU, g_hcK, 0);
    for (int i = 0; i < g_numLoose; ++i) {
        const Loose& L = g_loose[i];
        if (IsSmgClip(L.kind)) put(clipSM, nullptr, L.o, L.F, L.U, L.k, 0);
    }
    return n;
}

// What the canvas hook draws for the shotgun (with the held gun's actor): its slide, pumped back as far as it is, and -
// rolled over - its barrel assembly (the gun itself drawn as its receiver alone then: Motion_HideGunMag).
static int Sg_Draws(HolsterDraw* out, int max)
{
    CellRec* c = CurCell();
    SmgFrame g;
    if (max <= 0 || !SgDrawnApart(c) || !SmgGunFrame(g)) return 0;
    void* sm = SmgGunMesh();
    int n = 0;
    auto put = [&](V3 O, V3 X, V3 Z, int filter) {
        if (n >= max || !sm) return;
        HolsterDraw& d = out[n++];
        d.sm = sm; d.skinsFrom = g_heldTPDef; d.loc.X = O.x; d.loc.Y = O.y; d.loc.Z = O.z; d.rot = RotFromAxes(X, Z); d.scale = g.k * g.s; d.filter = filter;
    };
    V3 L2, U2; SgRollAxes(g, c->roll, L2, U2);
    put(SgPt(g, c->roll, -c->pump, 0.0f, 0.0f), g.F, U2, 15);              // the slide (its model's origin, moved with it)
    if (c->roll > 0.3f || c->rollDur > 0.0f) put(SgPt(g, c->roll, 0.0f, 0.0f, 0.0f), g.F, U2, 17);   // the barrel assembly
    return n;
}

// DC-17m blaster left-side charging handle drawn apart while locked forward or being racked back.
static int BlHandle_Draws(HolsterDraw* out, int max)
{
    CellRec* c = CurCell();
    V3 gO, gX, gY, gZ;
    if (max <= 0 || !BlHandleDrawnApart(c) || !GunFrameT(gO, gX, gY, gZ)) return 0;
    WeaponCfg* w = GetWeaponCfg(g_weaponName);
    void* sm = (w->sm && UE2_IsLive(w->sm)) ? w->sm : nullptr;
    if (!sm) return 0;
    const float kW = w->scale * g_gameDS;
    const float kM = kW / g_cfg.worldScale;
    V3 Ow = ToWorldPos(add(gO, mul(gX, c->boltPos * kM)));
    HolsterDraw& d = out[0];
    d.sm = sm; d.skinsFrom = g_heldTPDef;
    d.loc.X = Ow.x; d.loc.Y = Ow.y; d.loc.Z = Ow.z;
    d.rot = RotFromAxes(ToWorldDir(gX), ToWorldDir(gZ));
    d.scale = kW;
    d.filter = 30;
    return 1;
}
// Manual hip-holstered bacta revive tool: drawn in the gun hand when held (unless the engine temporarily switched
// to BactaHealer during an active PlayerUsing heal), or hanging on the back of the gun-hand hip when holstered.
static int Revive_Draws(HolsterDraw* out, int max)
{
    if (max <= 0 || !Revive_On() || !g_reviveSM) return 0;
    if (g_reviveHeld) {
        if (Revive_GameWeaponActive()) return 0;
        Hand& rh = g_hand[1];
        if (!rh.grip.valid || !rh.aim.valid) return 0;
        HolsterDraw& d = out[0];
        d.sm = g_reviveSM; d.skinsFrom = g_reviveDef;
        RevivePoseFromFrame(rh.grip.pos, rh.aim.F, rh.aim.U, d.loc, d.rot);
        d.scale = ReviveScale();
        d.filter = 0;
        return 1;
    }
    if (!HolstersVisible()) return 0;
    V3 P, F, R, U;
    if (!ReviveSlotFrame(P, F, R, U)) return 0;
    if (g_reviveRet.weapon && g_reviveRet.weapon == g_reviveSM) {
        float t = (float)((NowSec() - g_reviveRet.t0) / kRetDur);
        if (t >= 0.0f && t < 1.0f) {
            float e = 1.0f - (1.0f - t) * (1.0f - t);
            V3 f = add(mul(g_reviveRet.F, 1 - e), mul(F, e)), u = add(mul(g_reviveRet.U, 1 - e), mul(U, e));
            if (len(f) > 0.2f && len(u) > 0.2f) {
                P = add(mul(g_reviveRet.P, 1 - e), mul(P, e));
                F = norm(f);
                U = norm(sub(u, mul(F, dot(u, F))));
                R = cross(U, F);
            }
        }
    }
    HolsterDraw& d = out[0];
    d.sm = g_reviveSM; d.skinsFrom = g_reviveDef;
    RevivePoseFromFrame(P, F, U, d.loc, d.rot);
    d.scale = ReviveScale();
    d.filter = 0;
    return 1;
}

// The guns on your body you don't have out (drawn by the canvas hook with the held weapon's actor).
int Motion_HolsterDraws(HolsterDraw* out, int max)
{
    if (max <= 0) return 0;
    int n = Grenade_Draws(out, max);                     // grenades on your chest / in your hands (holsters or not)
    if (n < max) n += Smg_Draws(out + n, max - n);      // the SMG's latch and clips (holsters or not)
    if (n < max) n += Sg_Draws(out + n, max - n);       // the shotgun's slide and barrel assembly
    if (n < max) n += Cc_Draws(out + n, max - n);       // the concussion rifle's body broken open, its cells
    if (n < max) n += Bc_Draws(out + n, max - n);       // the bowcaster's magazine bars
    if (n < max) n += BlHandle_Draws(out + n, max - n); // DC-17m blaster's locked/sliding charging handle
    if (n < max) n += Revive_Draws(out + n, max - n);   // bacta revive tool (kept drawn during PlayerUsing!)
    if (n + 8 < max) n += Rl_Draws(out + n, max - n - 8);   // the rocket launcher's drums (leaving room for the guns on your
                                                        //  body and the DC-17m's modules)
    if (!HolstersVisible()) return n;
    int cur = CurSlot();
    for (int s = SL_HIP; s <= SL_BACK && n < max; ++s) {
        HSlot& sl = g_slots[s];
        if (!sl.weapon || !sl.sm || s == cur) continue;             // the gun you have out is drawn as itself
        if (g_rWant && g_rWant == sl.weapon) continue;             // on its way into your hand
        WeaponCfg* w = GetWeaponCfg(sl.cfg);
        if (!w->bboxTried) { w->bboxTried = true; BBoxFromMesh(sl.sm, w); }
        if (w->mf < 0 || w->mu < 0) continue;
        V3 P, F, R, U;
        if (!HolsterPose(s, sl.weapon, 1, P, F, R, U)) continue;
        HolsterDraw& d = out[n++];
        d.sm = sl.sm; d.skinsFrom = sl.def;
        void* ksm = nullptr; void* kdef = nullptr;
        if (s == SL_RIFLE && Module_KeptModel(sl.group, &ksm, &kdef)) { d.sm = ksm; d.skinsFrom = kdef; }   // (no module on it)
        d.scale = HolsterScale(w, sl.defDS);
        AnchorPose(w, d.scale, P, F, R, U, d.loc, d.rot);
        if (w->socket) d.scale *= w->sockS;                 // the model's own DrawScale (the pose used the socket frame's)
        d.filter = CellOutFilter(sl.weapon);
        if (s == SL_RIFLE && Module_BareRifle(sl.group)) d.filter = d.filter == 1 ? 7 : 6;   // the bare DC-17 core
    }
    if (n < max) n += Module_Draws(out + n, max - n);   // the DC-17m's modules on your chest / in your hand
    return n;
}

// ======================================================================== physical attachments
// To the game, the DC-17m's sniper and anti-armour modes are separate weapons, each with its own third-person
// model: the blaster's model plus a module (the long sniper barrel assembly, the anti-armour launcher on the
// left). With the DC-17m in your hand, the modules not on it hang on your chest (towards the free hand). Take one
// with the free hand's grip, line it up along the gun and push it back onto it until it locks: the game switches
// to that mode (fast swap, so at once). To go back to the blaster, brace the front of the gun as usual and pull
// that hand forward along the barrel: the module slides off the muzzle with it (a hand that merely stays put
// while the gun hand pulls the gun in to your shoulder doesn't count). Let go of a module and it goes back to
// your chest. The modules hang on your chest whenever the holsters show; they can be taken with the DC-17m out.
// A module on its own is drawn with its own model and every piece but the module left out (main.cpp); while one
// comes off, the gun in your hand is drawn with the blaster's model.
// The blaster's model is itself the bare DC-17 core plus the blaster barrel, so (BlasterBarrelModule) the barrel
// is a third module: it hangs on your chest too, comes off by hand (a squeeze on it - never from a brace, so the
// mode you fight in most can't lose its barrel to a slipping hand) and goes on like the others. To the game the
// bare core is still the blaster (that's the mode it switches to as a module comes off); it just doesn't fire until
// a barrel or a module is on it. Drawn: the blaster's model without the barrel's pieces (filters 6 / 7), the
// barrel alone with filter 5.
enum { MOD_SNIPER, MOD_AA, MOD_BL, MOD_N };
static const char* const kModName[MOD_N] = { "sniper", "anti-armour", "blaster barrel" };
// Each module's box in the gun model (model units: x forward, y right, z up) - read from the game's own models as it
// starts (art.cpp's gun parts). The modules are only worn once they're read (ModulesOn, ModulesWorn, BarrelModule).
// (v170: each on its own - one a mod's model hides doesn't take the other with it)
static bool ModPartReady(int p) { return (Art_Ready() & ART_PARTS) && (g_art.part[p].n > 0 || g_art.part[p].boxOnly); }
static bool ModPartsReady() { return ModPartReady(PART_SNIPER) || ModPartReady(PART_AA); }
static const float* ModBoxOf(int m)
{
    static const float none[6] = { 0, 0, 0, 0, 0, 0 };
    static const int part[MOD_N] = { PART_SNIPER, PART_AA, PART_BARREL };
    return (ModPartsReady() && m >= 0 && m < MOD_N) ? g_art.part[part[m]].box : none;
}
enum { MP_NONE, MP_FREE, MP_RAIL, MP_PULL };
struct RifleModel { void* weapon; void* sm; void* def; };
static RifleModel g_rm[4];                 // by inventory group: 1 blaster, 2 sniper, 3 anti-armour
static int    g_mHeld = -1;                // the module the free hand has (in the hand, on the rail, or pulling it off the gun)
static int    g_mPhase = MP_NONE;
static float  g_mS = 0.0f;                 // metres in front of the locked spot, along the gun (rail / pulling)
static V3     g_mRelO, g_mRelX, g_mRelZ;   // the held module's frame in the free hand's grip frame (F, R, U parts)
static float  g_mA0 = 0.0f;                // pulling: how far along the gun the free hand was when it took hold (+ dead zone)
static bool   g_mBrace = false;            // tracking a brace on a gun with a module on it (for a pull)
static V3     g_mBraceP;                   // ...where the free hand was then (tracking space)
static const float kPullDead = 0.045f;     // metres a braced hand may drift forward before the module moves (2.5 cm was
                                           // crossed by a bracing hand firing the sniper: the gun flashed to its bare core)
static const double kPullFireQuiet = 0.4;  // ...and none while you fire, or this long after (seconds): the shot's kick
static double g_mTrigT = -10.0;            // (the last time the trigger was held)
static const float kPullShow = 0.015f;     // a pull shows (the gun drawn without its module, the module sliding off it, no
                                           // shots) once the module is this far along (3 mm flashed the bare core for a
                                           // brace that shifted a little)
static float  g_mPullMax = 0.0f;           // furthest the module has come so far in this pull
static double g_mPullT = 0.0;              // ...and when (a pull that stalls just short of halfway re-seats: a grip shift)
static int    g_mSwGroup = 0;              // the game is to switch to this group: 2/3 a module locked on, 1 one came off
static int    g_mSwMod = -1;
static DWORD  g_mSwMs = 0, g_mSwNext = 0;
static bool   g_mGripEaten = false;        // this squeeze of the free grip went to a module
static bool   g_mDry = false;              // that module's mode is empty: it doesn't lock (dry click once)
static bool   g_mClear = true;             // a module just pulled off can't catch the rail again until it's clear of it
static DWORD  g_mActiveMs = 0;             // last time attachments were usable (short gaps while the game switches)
struct MRet { bool on; double t0; V3 O, X, Z; bool sounded; };
static MRet   g_mRet[MOD_N];               // a module flying back to your chest
static int    g_mLogs = 0;
static bool   g_mNearGun = false;          // the free hand is on the module on the gun (one tick as it gets there)
static bool   g_mAtChest = false;          // the module in your hand is at its spot on your chest (one tick as it gets there)
static bool   g_mGunArmed = true;          // toggle grip: false after a lock until the hand leaves the module (that press lets go)
static const float kStowR  = 0.10f;        // metres from its chest spot that letting go of a module stows it there
static bool   g_bare = false;              // the blaster barrel is off the DC-17m's core (its blaster mode): the core doesn't fire
static int    g_mKeep = 0;                 // the blaster is empty, which the game won't hold: a module come off, the game keeps
                                           //  the DC-17m in that module's mode (2 sniper, 3 anti-armour), drawn as the bare core
static bool   g_blGrab = false;            // the free hand has hold of the barrel on the gun: pulled away from it, it comes off
static V3     g_blGrabQ;                   // ...where that hand was (gun frame, metres) - reset while you fire (a steadying hand)
static V3     g_blGrabP;                   // ...and where it was in the room (the pull must be the hand's own: the gun swung or
                                           // pulled in under a still hand isn't one)
static const float kBarrelPull = 0.05f;    // metres the hand must pull away for the barrel to come off
static bool   g_mBlocked = false;          // a module was pushed at a gun that still has its barrel (felt once per try)

static int CurGroup() { return (g_weaponActor && GetTickCount() - g_weaponSeenMs < 1000) ? GroupOf(g_weaponActor) : -1; }
// The blaster barrel is an attachment too (and the attachments are in use at all, and the barrel can be told apart
// from the core in the game's model - main.cpp).
static bool BarrelModule()
{
    return g_cfg.blasterBarrel && g_cfg.physicalAttachments && g_cfg.holsters && g_cfg.hands && g_cfg.thirdPersonWeapon &&
           RCVR_BarrelCutOK();
}
static bool Bare() { return g_bare && BarrelModule() && g_rm[1].sm; }   // the DC-17m's core has no barrel (in its blaster mode)
static bool BareInHand()                                                 // ...and it's the game's weapon now (as the game has
{                                                                        // it - not as last drawn, so a tracking gap can't fire it)
    void* pw = PawnWeapon();
    return Bare() && pw && pw == g_rm[1].weapon;
}
// The DC-17m's blaster has no ammo left. The game won't hold an empty weapon (its Idle state switches straight to one
// with ammo - that's what put the pistol in your hand), so with the blaster empty, a module that comes off can't take
// the DC-17m back to its blaster mode as it does: the game keeps it in that module's mode, and it's drawn as the bare
// core, nothing on it, its trigger dead (g_mKeep) - until a module goes on (that one: nothing to switch; the other:
// the game switches to it) or the blaster has ammo again (then it's the blaster's bare core, as usual).
static bool BlasterEmpty() { return g_rm[1].weapon && !WeaponHasAmmo(g_rm[1].weapon); }
static bool KeptInHand()
{
    if (!g_mKeep || CurSlot() != SL_RIFLE || CurGroup() != g_mKeep) return false;
    void* pw = PawnWeapon();                                             // (as the game has it, as BareInHand)
    return pw && pw == g_rm[g_mKeep].weapon;
}
static bool Module_Busy()    { return g_mHeld >= 0 || g_mGripEaten || g_blGrab; }
static bool Module_Gripping() { return g_blGrab; }
static bool Module_InHand()  { return g_mHeld >= 0 && (g_mPhase == MP_FREE || g_mPhase == MP_RAIL); }
static bool Module_Pulling() { return g_mHeld >= 0 && g_mPhase == MP_PULL; }
static bool Module_BlocksFire()
{
    return g_mSwGroup != 0 || (g_mHeld >= 0 && (g_mPhase == MP_RAIL || (g_mPhase == MP_PULL && g_mS > kPullShow))) ||
           BareInHand() || KeptInHand();                       // the bare core: no barrel, no shot
}
static void Module_ClearBareAndHeld()
{
    g_bare = false; g_mKeep = 0; g_blGrab = false; g_mSwGroup = 0; g_mSwMod = -1;
    if (g_mHeld >= 0) { g_mHeld = -1; g_mPhase = MP_NONE; g_mAtChest = false; }
}
static void Module_Reset()
{
    g_mHeld = -1; g_mPhase = MP_NONE; g_mSwGroup = 0; g_mSwMod = -1; g_mGripEaten = false; g_mDry = false; g_mBrace = false;
    g_mNearGun = false; g_mAtChest = false; g_mGunArmed = true; g_bare = false; g_blGrab = false; g_mBlocked = false; g_mKeep = 0;
    memset(g_rm, 0, sizeof(g_rm)); memset(g_mRet, 0, sizeof(g_mRet));
}
static float ModK() { return ExactGunK() / g_cfg.worldScale; }           // metres per model unit (the gun's own scale)

// The DC-17m's three models, from the inventory (each mode's AttachmentClass defaults).
static void Module_Scan()
{
    HOffs* o = HO();
    if (!o) return;
    static const char* const want[4] = { nullptr, "DC17mBlaster", "DC17mSniper", "DC17mAntiArmor" };
    for (int g = 1; g <= 3; ++g) {
        RifleModel r = {};
        void* inv = InvWeaponOfGroup(g);
        if (inv) {
            void* att = *(void**)((uint8_t*)inv + o->att);
            void* def = UE2_DefaultObject(att);
            void* sm = (def && !IsBadReadPtr((uint8_t*)def + o->sm, 4)) ? *(void**)((uint8_t*)def + o->sm) : nullptr;
            const char* nm = sm ? UE2_ObjName(sm) : nullptr;
            if (sm && nm && _stricmp(nm, want[g]) == 0) { r.weapon = inv; r.sm = sm; r.def = def; }
            else {
                static int bad = 0;
                if (bad++ < 4) Log("Attachments: DC-17m group %d has model '%s', not %s - that mode has no module to show", g, nm ? nm : "?", want[g]);
            }
        }
        if (r.weapon != g_rm[g].weapon && g_mLogs++ < 60)
            Log("Attachments: %s %s", g == 1 ? "blaster" : kModName[g - 2], r.weapon ? "carried" : "not carried");
        g_rm[g] = r;
    }
}
static int  ModGroup(int m) { return m == MOD_BL ? 1 : 2 + m; }     // the DC-17m mode (inventory group) module m makes
static bool ModuleCarried(int m)
{
    if (m == MOD_BL) return BarrelModule() && g_rm[1].weapon && g_rm[1].sm;
    return g_rm[2 + m].weapon && g_rm[2 + m].sm && g_rm[1].sm && ModPartReady(m == MOD_SNIPER ? PART_SNIPER : PART_AA);
}

// The DC-17m in your hand: its model's origin and axes (x barrel, y right, z top) in tracking space, as drawn.
static bool GunFrameT(V3& O, V3& X, V3& Y, V3& Z)
{
    WeaponCfg* w = GetWeaponCfg(g_weaponName);
    if (!w->haveBox || ExactGrip(w) != 0 || !g_hand[1].grip.valid) return false;
    V3 F, R, U;
    if (!GunFrameAxes(w, 1, true, F, R, U)) return false;
    float ax = w->gx, ay = w->gy, az = w->gz, hA, hU;
    if (GunHandle(w, hA, hU)) { float k = w->scale * g_gameDS; ax += hA * k; az += hU * k; }
    O = sub(g_hand[1].grip.pos, mul(add(add(mul(F, ax), mul(R, ay)), mul(U, az)), 1.0f / g_cfg.worldScale));
    X = F; Y = R; Z = U;
    return true;
}
static bool ModulesOn()
{
    return g_cfg.physicalAttachments && g_cfg.holsters && Holster_On() && Holster_GunOut() && CurSlot() == SL_RIFLE &&
           g_rm[1].sm && !Menu_IsOpen() && ModPartsReady();
}
// The frame the modules hang in: a point at the base of your skull (the headset minus a neck model), so looking down
// doesn't swing them about, turned with your body (the holsters' yaw). `side` is +1 towards the free hand.
static bool ModBodyFrame(V3& N, V3& fwd, V3& right, V3& up, float& side)
{
    Pose H;
    if (!g_hsYawInit || !HeadPose(H)) return false;
    N = sub(sub(H.pos, mul(H.U, 0.075f)), mul(H.F, 0.08f));
    float c = cosf(g_hsYaw), sn = sinf(g_hsYaw);
    fwd = v3(c, sn, 0); right = v3(-sn, c, 0); up = v3(0, 0, 1);
    side = g_cfg.leftHanded ? 1.0f : -1.0f;
    return true;
}
// Module m's spot: metres forward / towards the free hand / down (to the middle of its box) - and its rcvr.ini keys.
static float* ModSpot(int m, int axis)                      // axis 0 forward, 1 side, 2 down
{
    static float* const k[MOD_N][3] = {
        { &g_cfg.chestSniperFwd, &g_cfg.chestSniperSide, &g_cfg.chestSniperDown },
        { &g_cfg.chestAAFwd,     &g_cfg.chestAASide,     &g_cfg.chestAADown },
        { &g_cfg.chestBlFwd,     &g_cfg.chestBlSide,     &g_cfg.chestBlDown } };
    return k[m][axis];
}
static const char* const kModKey[MOD_N][3] = {
    { "SniperModuleForward",     "SniperModuleSide",     "SniperModuleDown" },
    { "AntiArmourModuleForward", "AntiArmourModuleSide", "AntiArmourModuleDown" },
    { "BlasterModuleForward",    "BlasterModuleSide",    "BlasterModuleDown" } };
// Where module m hangs: upright on your chest towards the free hand, muzzle down, its top facing out.
static bool ChestPose(int m, V3& O, V3& X, V3& Z)
{
    V3 N, fwd, right, up; float side;
    if (!ModBodyFrame(N, fwd, right, up, side)) return false;
    V3 C = add(N, add(add(mul(fwd, *ModSpot(m, 0)), mul(right, side * *ModSpot(m, 1))), mul(up, -*ModSpot(m, 2))));
    X = norm(add(mul(up, -1.0f), mul(fwd, 0.09f)));         // muzzle down, leaning out a little with your chest
    Z = norm(sub(fwd, mul(X, dot(fwd, X))));                 // its top facing out
    V3 Y = cross(Z, X);
    const float* b = ModBoxOf(m); float k = ModK();
    V3 mid = v3((b[0] + b[3]) * 0.5f, (b[1] + b[4]) * 0.5f, (b[2] + b[5]) * 0.5f);
    O = sub(C, mul(add(add(mul(X, mid.x), mul(Y, mid.y)), mul(Z, mid.z)), k));
    if (g_mRet[m].on) {                                       // still flying back from your hand
        float t = (float)((NowSec() - g_mRet[m].t0) / kRetDur);
        if (t >= 0.0f && t < 1.0f) {
            float e = 1.0f - (1.0f - t) * (1.0f - t);
            V3 x = add(mul(g_mRet[m].X, 1 - e), mul(X, e)), z = add(mul(g_mRet[m].Z, 1 - e), mul(Z, e));
            if (len(x) > 0.2f && len(z) > 0.2f) {
                O = add(mul(g_mRet[m].O, 1 - e), mul(O, e));
                X = norm(x); Z = norm(sub(z, mul(X, dot(z, X))));
            }
        }
    }
    return true;
}
// Distance (metres) from point P to module m's box, with the module's frame O/X/Z; q = P in model units.
static float ModBoxDist(int m, V3 P, V3 O, V3 X, V3 Z, V3* qOut, V3* cOut)
{
    float k = ModK();
    V3 Y = cross(Z, X), d = sub(P, O);
    V3 q = v3(dot(d, X) / k, dot(d, Y) / k, dot(d, Z) / k);
    const float* b = ModBoxOf(m);
    V3 c = v3(q.x < b[0] ? b[0] : q.x > b[3] ? b[3] : q.x, q.y < b[1] ? b[1] : q.y > b[4] ? b[4] : q.y, q.z < b[2] ? b[2] : q.z > b[5] ? b[5] : q.z);
    if (qOut) *qOut = q;
    if (cOut) *cOut = c;
    return len(sub(q, c)) * k;
}
static V3 ModMid(int m, V3 O, V3 X, V3 Z)                  // the middle of module m's box, with its frame O/X/Z
{
    const float* b = ModBoxOf(m); float k = ModK(); V3 Y = cross(Z, X);
    return add(O, mul(add(add(mul(X, (b[0] + b[3]) * 0.5f), mul(Y, (b[1] + b[4]) * 0.5f)), mul(Z, (b[2] + b[5]) * 0.5f)), k));
}
static void HoldFrom(V3 O, V3 X, V3 Z)                     // the module stays where the hand took it
{
    const Pose& h = g_hand[0].grip;
    V3 d = sub(O, h.pos);
    g_mRelO = v3(dot(d, h.F), dot(d, h.R), dot(d, h.U));
    g_mRelX = v3(dot(X, h.F), dot(X, h.R), dot(X, h.U));
    g_mRelZ = v3(dot(Z, h.F), dot(Z, h.R), dot(Z, h.U));
}
static bool HeldPose(V3& O, V3& X, V3& Z)
{
    const Pose& h = g_hand[0].grip;
    if (!h.valid) return false;
    O = add(h.pos, add(add(mul(h.F, g_mRelO.x), mul(h.R, g_mRelO.y)), mul(h.U, g_mRelO.z)));
    X = norm(add(add(mul(h.F, g_mRelX.x), mul(h.R, g_mRelX.y)), mul(h.U, g_mRelX.z)));
    V3 z = add(add(mul(h.F, g_mRelZ.x), mul(h.R, g_mRelZ.y)), mul(h.U, g_mRelZ.z));
    Z = norm(sub(z, mul(X, dot(z, X))));
    return true;
}
static void ReturnToChest(int m, V3 O, V3 X, V3 Z)
{
    MRet& r = g_mRet[m];
    r.on = true; r.t0 = NowSec(); r.O = O; r.X = X; r.Z = Z; r.sounded = false;
}
// The game is to switch the DC-17m to group g (fast swap ends its animations).
static void AskSwitch(int g)
{
    DWORD ms = GetTickCount();
    g_mSwGroup = g; g_mSwMs = ms; g_mSwNext = 0;
    void* target = g_rm[g].weapon;
    void* pw = PawnWeapon();
    if (pw && pw != target && WeaponSettled(pw) && !RefusesSwitch(pw)) { RequestSwitch(g); g_mSwNext = ms + 150; }
    if (g_cfg.fastSwap && target) { g_ffTarget = target; g_ffUntil = ms + 3000; }
}
static void Module_GameTick()
{
    if (!g_mSwGroup) return;
    DWORD now = GetTickCount();
    void* target = g_rm[g_mSwGroup].weapon;
    void* pw = PawnWeapon();
    if (!target || !pw || pw == target) return;
    if (WeaponSettled(pw) && !RefusesSwitch(pw) && now >= g_mSwNext && now - g_mSwMs < 4000) {
        bool ok = RequestSwitch(g_mSwGroup);
        g_mSwNext = now + 150;
        if (g_cfg.fastSwap) { g_ffTarget = target; g_ffUntil = now + 3000; }
        static int logs = 0;
        if (logs++ < 20) Log("Attachments: asked the game again for the %s (%s)", g_mSwGroup == 1 ? "blaster" : kModName[g_mSwGroup - 2], ok ? "SwitchWeapon" : "SwitchWeapon NOT found");
    }
}
static void Lock(int m)
{
    if (m == MOD_BL && KeptInHand()) {                         // the blaster barrel on a core whose blaster is empty: the
        if (!g_mDry) {                                         // game won't take the blaster out, so it won't lock
            g_mDry = true;
            Snd(g_cfg.sndDry); Buzz(0, 500, 0.03); BuzzLater(0, 0.08, 500, 0.03);
            if (g_mLogs++ < 60) Log("Attachments: blaster barrel - the blaster has no ammo, it won't lock (put a module on instead)");
        }
        g_mS = 0.006f;
        return;
    }
    if (m == MOD_BL) {                                         // the blaster barrel: the game has the blaster out already
        g_mS = 0.0f;
        Snd(g_cfg.sndAttachLock);
        Buzz(0, 3999, 0.06); Buzz(1, 3999, 0.06); BuzzLater(1, 0.09, 2000, 0.04);
        g_braceBlock = true;                                   // no brace until that squeeze is let go
        if (g_cfg.gripMode == 1) g_mGunArmed = false;          // (toggle grip: your next press there lets go, it doesn't take it off)
        g_bare = false; g_mHeld = -1; g_mPhase = MP_NONE; g_mAtChest = false;
        if (g_mLogs++ < 60) Log("Attachments: blaster barrel locked on - the DC-17m is a blaster again");
        return;
    }
    void* target = g_rm[2 + m].weapon;
    if (!target || !WeaponHasAmmo(target)) {                  // that mode is empty: it won't lock
        if (!g_mDry) {
            g_mDry = true;
            Snd(g_cfg.sndDry); Buzz(0, 500, 0.03); BuzzLater(0, 0.08, 500, 0.03);
            if (g_mLogs++ < 60) Log("Attachments: %s module - no ammo for it, it won't lock", kModName[m]);
        }
        g_mS = 0.006f;
        return;
    }
    g_mS = 0.0f;
    Snd(g_cfg.sndAttachLock);
    Buzz(0, 3999, 0.06); Buzz(1, 3999, 0.06); BuzzLater(1, 0.09, 2000, 0.04);
    g_braceBlock = true;                                       // no brace until that squeeze is let go
    if (g_cfg.gripMode == 1) g_mGunArmed = false;              // (toggle grip: your next press there lets go, it doesn't take it off)
    if (KeptInHand() && 2 + m == g_mKeep) {                    // the game has the DC-17m in that mode already: it's simply on
        g_mKeep = 0; g_bare = false; g_mHeld = -1; g_mPhase = MP_NONE; g_mAtChest = false;
        if (g_mLogs++ < 60) Log("Attachments: %s module locked on - the DC-17m is the %s again", kModName[m], kModName[m]);
        return;
    }
    AskSwitch(2 + m);
    g_mSwMod = m;
    if (g_mLogs++ < 60) Log("Attachments: %s module locked on - switching the DC-17m to it", kModName[m]);
}

static int RifleGroupNow();
// Module m is on the DC-17m now, as the game has it (in your hand or on your back): its mode - the barrel, the blaster
// mode unless the core is bare. (Kept in a module's mode with its blaster empty: nothing is on it.)
static bool OnGunNow(int m)
{
    int g = RifleGroupNow();
    if (g_mKeep && g == g_mKeep) return false;
    return m == MOD_BL ? g == 1 && !Bare() : g == 2 + m;
}
// A module come off the DC-17m (m: the one that was on it), its blaster empty: the game keeps it in that module's mode,
// nothing on its core (see BlasterEmpty).
static void KeepBare(int m)
{
    g_mKeep = 2 + m;
    if (g_mLogs++ < 60) Log("Attachments: %s module taken off, the blaster empty - the game won't hold an empty blaster, so to it the DC-17m "
                            "stays the %s, drawn as the bare core: put a module on it to fire", kModName[m], kModName[m]);
}
// The module in your hand is at its own spot on your chest (its holster): the module, or the hand holding it.
static bool AtChestSpot(int m)
{
    V3 hO, hX, hZ, cO, cX, cZ;
    if (!HeldPose(hO, hX, hZ) || !ChestPose(m, cO, cX, cZ)) return false;
    return ModBoxDist(m, ModMid(m, cO, cX, cZ), hO, hX, hZ, nullptr, nullptr) < kStowR ||
           ModBoxDist(m, g_hand[0].grip.pos, cO, cX, cZ, nullptr, nullptr) < kStowR;
}
// "Place attachments" (menu): module m, let go of at O/X/Z, hangs right there from now on - its spot (the middle of its
// box, in the frame it hangs in) saved to rcvr.ini. Not too far from your body, though: then it floats back as usual.
static bool PlaceModule(int m, V3 O, V3 X, V3 Z)
{
    V3 N, fwd, right, up; float side;
    if (!ModBodyFrame(N, fwd, right, up, side)) return false;
    V3 d = sub(ModMid(m, O, X, Z), N);
    float f = dot(d, fwd), sd = dot(d, right) * side, dn = -dot(d, up);
    if (f < -0.40f || f > 0.45f || fabsf(sd) > 0.50f || dn < 0.0f || dn > 1.10f) {
        if (g_mLogs++ < 60) Log("Attachments: %s let go too far from your body to hang there (%.2f m forward, %.2f m to the side, "
                                "%.2f m down) - back to its spot", kModName[m], f, sd, dn);
        return false;
    }
    float v[3] = { f, sd, dn };
    for (int a = 0; a < 3; ++a) {
        *ModSpot(m, a) = v[a];
        char b[32]; snprintf(b, sizeof(b), "%.3f", v[a]);
        WritePrivateProfileStringA("VR", kModKey[m][a], b, g_iniPath);
    }
    if (g_mLogs++ < 60) Log("Attachments: %s placed - it hangs %.2f m forward of your neck, %.2f m towards your free hand, %.2f m down "
                            "(saved)", kModName[m], f, sd, dn);
    return true;
}
// "Reset attachment spots" (menu): every module back to where it hangs by default (their keys taken out of rcvr.ini).
void Motion_ResetModuleSpots()
{
    Config def;
    float d[MOD_N][3] = { { g_cfg.chestFwd, def.chestSniperSide, def.chestSniperDown },
                          { g_cfg.chestFwd, def.chestAASide,     def.chestAADown },
                          { g_cfg.chestFwd, def.chestBlSide,     def.chestBlDown } };
    for (int m = 0; m < MOD_N; ++m)
        for (int a = 0; a < 3; ++a) { *ModSpot(m, a) = d[m][a]; WritePrivateProfileStringA("VR", kModKey[m][a], nullptr, g_iniPath); }
    Log("Attachments: every attachment's spot back to its default");
}
// You let go of the module in your hand (O/X/Z: where it is): it floats back to its holster on your chest - or, let go
// right at its spot, it clicks straight in. (With "Place attachments" on, one let go of in your hand - `free` - hangs
// where you let go of it.)
static void LetGoOf(int m, V3 O, V3 X, V3 Z, bool atChest, bool free)
{
    if (free && g_cfg.placeModules && PlaceModule(m, O, X, Z)) {
        ReturnToChest(m, O, X, Z);                             // (it settles upright, right there)
        g_mRet[m].sounded = true;
        Snd(g_cfg.sndHolster);
        Buzz(0, 2500, 0.03); BuzzLater(0, 0.09, 2500, 0.025);  // a double tick: placed
        g_mHeld = -1; g_mPhase = MP_NONE; g_mAtChest = false;
        if (g_cfg.gripMode == 1) g_mGripEaten = true;
        return;
    }
    ReturnToChest(m, O, X, Z);
    if (atChest) {
        g_mRet[m].sounded = true;
        Snd(g_cfg.sndHolster);
        Buzz(0, 2500, 0.03);
        if (g_mLogs++ < 60) Log("Attachments: %s module put back in its holster on your chest", kModName[m]);
    } else {
        Buzz(0, 1200, 0.015);
        if (g_mLogs++ < 60) Log("Attachments: %s module let go - back to your chest", kModName[m]);
    }
    g_mHeld = -1; g_mPhase = MP_NONE; g_mAtChest = false;
    if (g_cfg.gripMode == 1) g_mGripEaten = true;              // (toggle grip: that press is used - no cell, no brace)
}

static void Module_Input(float)
{
    DWORD nowMs = GetTickCount();
    double now = NowSec();
    if (!eLGrip.down) g_mGripEaten = false;
    for (int m = 0; m < MOD_N; ++m) {                          // a module reaching your chest: a soft clack
        MRet& r = g_mRet[m];
        if (r.on && !r.sounded && now - r.t0 >= kRetDur) { r.sounded = true; Snd(g_cfg.sndHolster); Buzz(0, 1200, 0.012); }
        if (r.on && now - r.t0 > kRetDur + 0.3) r.on = false;
    }
    {   // The bare core: whenever the game puts the DC-17m in its sniper or anti-armour mode, that module is on it - and
        // coming back to the blaster from there the game's own way (the right stick, a mode run dry) brings the barrel
        // with it, as the right stick always has. (Our own way, a module coming off, leaves the core bare again.)
        static int lastRG = 0;
        int rg = RifleGroupNow();
        if (rg != lastRG) {
            if ((rg == 2 || rg == 3) && g_bare) {
                g_bare = false;
                if (g_mLogs++ < 60) Log("Attachments: the DC-17m is in %s mode - its barrel counts as on again (the game's own switch back to the blaster brings it)", kModName[rg - 2]);
            }
            if (g_mKeep && rg != g_mKeep) g_mKeep = 0;          // (in another mode now: that mode's module, or the barrel, is on it)
            lastRG = rg;
        }
        if (!BarrelModule()) g_bare = false;                   // (turned off: the barrel is simply on)
        if (g_mKeep && !(g_cfg.physicalAttachments && g_cfg.holsters && g_cfg.hands && g_cfg.thirdPersonWeapon))
            g_mKeep = 0;                                       // (attachments or holsters turned off: the game's mode, module on)
        if (!ModuleCarried(MOD_BL)) {
            g_blGrab = false;
            if (g_mHeld == MOD_BL) { g_mHeld = -1; g_mPhase = MP_NONE; g_mAtChest = false; }
        }
    }
    int g = CurGroup();
    // the game's switch: done, or given up on
    if (g_mSwGroup) {
        void* pw = PawnWeapon();
        if (g == g_mSwGroup && pw && pw == g_rm[g_mSwGroup].weapon && WeaponSettled(pw)) {
            if (g_mSwGroup >= 2 && g_mHeld == g_mSwMod && g_mPhase == MP_RAIL) { g_mHeld = -1; g_mPhase = MP_NONE; }
            if (g_mLogs++ < 60) Log("Attachments: the DC-17m is now the %s (%u ms)%s", g_mSwGroup == 1 ? "blaster" : kModName[g_mSwGroup - 2], nowMs - g_mSwMs,
                                    g_mSwGroup == 1 && Bare() ? " - the bare core: it fires once the blaster barrel or a module is on it" : "");
            g_mSwGroup = 0;
        } else if (nowMs - g_mSwMs > 4000) {
            if (g_mLogs++ < 60) Log("Attachments: the game didn't switch the DC-17m to the %s", g_mSwGroup == 1 ? "blaster" : kModName[g_mSwGroup - 2]);
            if (g_mSwGroup == 1 && !KeptInHand()) g_bare = false;   // the module stays on (below); the barrel comes back with the blaster
                                                                // (kept in a module's mode: still the bare core)
            if (g_mHeld >= 0) {
                V3 O, X, Z;
                if (g_mSwGroup >= 2 && g_mPhase == MP_RAIL && (g_cfg.gripMode == 1 || eLGrip.down)) {
                    g_mPhase = MP_FREE; g_mClear = false;     // it didn't lock: still in your hand until you let go
                } else {
                    if (g_mSwGroup >= 2 && HeldPose(O, X, Z)) ReturnToChest(g_mHeld, O, X, Z);
                    g_mHeld = -1; g_mPhase = MP_NONE;        // (pulled off but the blaster didn't come out: it's still on the gun)
                }
            }
            Buzz(0, 500, 0.03); BuzzLater(0, 0.08, 500, 0.03);
            g_mSwGroup = 0; g_mGunArmed = true;
        }
    }
    // kept in a module's mode, its core bare, and the blaster has ammo again (picked up): the bare core is the blaster's,
    // as usual (it looks no different - it still fires once a barrel or module is on it)
    static DWORD keptRestoreMs = 0;
    if (nowMs - keptRestoreMs > 5000 && KeptInHand() && Holster_GunOut() && !g_mSwGroup && g_mHeld < 0 && !BlasterEmpty()) {
        keptRestoreMs = nowMs;
        g_bare = true;
        AskSwitch(1); g_mSwMod = -1;
        if (g_mLogs++ < 60) Log("Attachments: the blaster has ammo again - the DC-17m's bare core is its blaster again");
    }
    V3 gO, gX, gY, gZ;
    bool on = ModulesOn() && GunFrameT(gO, gX, gY, gZ);
    if (on) g_mActiveMs = nowMs;
    if (!on) {
        g_mBrace = false; g_blGrab = false;
        bool toggleG = g_cfg.gripMode == 1;
        if (g_mHeld >= 0 && g_mPhase == MP_RAIL && !g_mSwGroup && nowMs - g_mActiveMs > 400) {
            g_mPhase = MP_FREE; g_mClear = false;                   // it was on the rail, not locked: back in your hand
        }
        if (g_mHeld >= 0 && g_mPhase == MP_FREE && g_cfg.physicalAttachments && g_cfg.holsters && g_cfg.hands &&
            g_cfg.thirdPersonWeapon && g_rm[1].sm && ModuleCarried(g_mHeld)) {
            // The DC-17m went away (holstered, another gun, the menu): the module stays in your hand until you let go.
            int m = g_mHeld;
            if (OnGunNow(m) && g_mSwGroup != 1) {                    // the DC-17m was switched to that mode some other
                g_mHeld = -1; g_mPhase = MP_NONE; g_mAtChest = false;  // way (the right stick): the module is on it now
                return;
            }
            if (!Menu_IsOpen()) {
                bool at = AtChestSpot(m);
                if (at && !g_mAtChest) Buzz(0, 900, 0.015);
                g_mAtChest = at;
            }
            bool letGo = toggleG ? eLGrip.pressed && !g_mGripEaten : !eLGrip.down;
            V3 O, X, Z;
            if (letGo) {
                if (HeldPose(O, X, Z)) LetGoOf(m, O, X, Z, g_mAtChest, true);
                else { g_mHeld = -1; g_mPhase = MP_NONE; g_mAtChest = false; }
            }
            return;
        }
        // (a frame or two without the gun while the game swaps its model is normal)
        if (g_mHeld >= 0 && nowMs - g_mActiveMs > 400 && !g_mSwGroup) {
            if (g_mLogs++ < 60) Log("Attachments: the DC-17m left your hand - the %s module stays where it was", kModName[g_mHeld]);
            g_mHeld = -1; g_mPhase = MP_NONE;
        }
        return;
    }
    Hand& lh = g_hand[0];
    float S = g_cfg.attachStroke;
    int onGun = KeptInHand() ? -1 :                                        // (kept: the bare core, nothing on it)
                g == 2 ? MOD_SNIPER : g == 3 ? MOD_AA : (g == 1 && ModuleCarried(MOD_BL) && !g_bare) ? MOD_BL : -1;
    bool toggle = g_cfg.gripMode == 1;
    if (onGun != MOD_BL || g_mHeld >= 0) g_blGrab = false;

    // switched to that mode some other way (the right stick): the module in your hand is on the gun now
    if (g_mHeld >= 0 && g_mPhase == MP_FREE && onGun == g_mHeld && g_mSwGroup != 1) { g_mHeld = -1; g_mPhase = MP_NONE; }

    if (g_mHeld < 0 && Grenade_Busy(0)) { g_mBrace = false; return; }   // that hand has a grenade
    if (BlHandle_Busy() || BlHandle_WantGrab()) { g_mBrace = false; g_blGrab = false; return; }   // locked DC-17m charging handle takes priority over barrel removal
    if (g_mHeld < 0) {
        // The blaster barrel never comes off from a brace (the blaster is the mode you fight in: a bracing hand that
        // slips forward mustn't cost you your barrel) - only by hand, below.
        if (onGun == MOD_BL && g_twoHanded) { g_mBrace = false; g_mNearGun = true; g_blGrab = false; return; }
        // Bracing the front of a gun that has a module on it: pulling that hand forward along the barrel starts
        // to slide the module off. Measured from the furthest-back point of the brace, and the hand itself must
        // move forward (pulling the gun in to your shoulder moves the gun hand back - that isn't a pull).
        if (onGun >= 0 && g_twoHanded && lh.grip.valid && !g_mSwGroup && ModuleCarried(onGun)) {
            float a = dot(sub(lh.grip.pos, gO), gX);
            if (eRTrig.down) g_mTrigT = now;
            bool firing = now - g_mTrigT < kPullFireQuiet;               // (firing: the brace measured afresh from where
            if (!g_mBrace || firing) { g_mBrace = true; g_mA0 = a; g_mBraceP = lh.grip.pos; }   //  the hand is after)
            if (a < g_mA0) g_mA0 = a;
            float rel = a - g_mA0;
            if (rel < 0.01f) g_mBraceP = lh.grip.pos;                        // (swinging the braced gun round moves the hand too)
            float own = dot(sub(lh.grip.pos, g_mBraceP), gX);
            if (rel > kPullDead && own > 0.6f * kPullDead) {
                g_mHeld = onGun; g_mPhase = MP_PULL; g_mS = 0.0f;
                g_mA0 += kPullDead; g_mPullMax = 0.0f; g_mPullT = now;
                Buzz(0, 1800, 0.015);
                if (g_mLogs++ < 60) Log("Attachments: pulling the %s module off the gun", kModName[onGun]);
            }
            g_mNearGun = true;                                                // (no tick for it once the brace lets go)
            return;
        }
        g_mBrace = false;
        if (!lh.grip.valid || Reload_HoldsCell() || g_mSwGroup) { g_mNearGun = false; g_blGrab = false; return; }
        // The module on the gun, taken in your hand: squeeze on it (anywhere on it but from below - that's the brace)
        // and it unclips into your hand, the gun back to the blaster. Like any module in your hand, let go of it and it
        // floats back to its holster on your chest.
        if (onGun >= 0 && ModuleCarried(onGun)) {
            V3 hd = sub(lh.grip.pos, gO), hq = v3(dot(hd, gX), dot(hd, gY), dot(hd, gZ));   // the hand in the gun's frame
            if (g_blGrab) {
                // Holding the barrel on the gun: pull your hand away from where you took hold (5 cm) and it comes off
                // with it. A hand that just steadies the gun stays put on it - and while you fire, it doesn't count.
                bool letGo = toggle ? eLGrip.pressed && !g_mGripEaten : !eLGrip.down;
                if (letGo) {
                    g_blGrab = false;
                    if (toggle) g_mGripEaten = true;
                    Buzz(0, 600, 0.01);
                    if (g_mLogs++ < 60) Log("Attachments: let go of the blaster barrel - it stays on the gun");
                    return;
                }
                if (eRTrig.down) { g_blGrabQ = hq; g_blGrabP = lh.grip.pos; }
                V3 rel = sub(hq, g_blGrabQ);
                float pulled = len(rel);
                if (pulled < 0.5f * kBarrelPull) g_blGrabP = lh.grip.pos;   // still on its spot: moving with the gun (both hands)
                if (pulled < kBarrelPull) { g_mNearGun = true; return; }    // - its own movement counts from where it leaves it
                V3 dirW = mul(add(add(mul(gX, rel.x), mul(gY, rel.y)), mul(gZ, rel.z)), 1.0f / pulled);
                if (dot(sub(lh.grip.pos, g_blGrabP), dirW) < 0.6f * (pulled - 0.5f * kBarrelPull)) {
                    if (ModBoxDist(MOD_BL, lh.grip.pos, gO, gX, gZ, nullptr, nullptr) > 0.10f) {   // the gun swung away from
                        g_blGrab = false;                                                          // under your hand: your hand
                        Buzz(0, 600, 0.01);                                                        // isn't on it any more
                        if (g_mLogs++ < 60) Log("Attachments: the gun moved away from your hand - the blaster barrel stays on");
                    } else g_mNearGun = true;
                    return;
                }
                // off: it keeps its place in your hand from when you took hold of it
                V3 O = sub(lh.grip.pos, add(add(mul(gX, g_blGrabQ.x), mul(gY, g_blGrabQ.y)), mul(gZ, g_blGrabQ.z)));
                HoldFrom(O, gX, gZ);
                g_blGrab = false;
                g_mHeld = MOD_BL; g_mPhase = MP_FREE; g_mS = 0.0f; g_mGripEaten = true; g_mBrace = false;
                g_mClear = false; g_mDry = false; g_mAtChest = false; g_mRet[MOD_BL].on = false;
                g_bare = true;
                Snd(g_cfg.sndAttachRelease);
                Buzz(0, 2500, 0.04); Buzz(1, 1500, 0.02);
                if (g_mLogs++ < 60) Log("Attachments: blaster barrel pulled off the gun - the bare core won't fire until a barrel or module is on it");
                return;
            }
            V3 q;
            bool onMod = ModBoxDist(onGun, lh.grip.pos, gO, gX, gZ, &q, nullptr) < g_cfg.moduleRadius;
            if (onMod && onGun == MOD_BL && q.z < ModBoxOf(MOD_BL)[2] - 1.0f) onMod = false;   // the barrel sits on top: from its own
                                                                                // height up (lower down is the cell's, and the brace's)
            if (onMod && g_cfg.twoHanded) {                                     // under the gun is the brace's (as UnderGun says;
                int t = UnderGunTest(HeldCfg(), lh.grip.pos, nullptr, nullptr);  // can't tell: the brace's, but the barrel only
                if (t == 1 || (t == -1 && onGun != MOD_BL)) onMod = false;      // comes off by hand)
            }
            if (onMod && !g_mNearGun) ReachTick(0);
            g_mNearGun = onMod;
            if (!onMod) g_mGunArmed = true;
            if (onMod && eLGrip.pressed && !g_mGripEaten && !g_mGunArmed) {    // toggle grip: the press after a lock lets go
                g_mGunArmed = true; g_mGripEaten = true;
                return;
            }
            if (onMod && eLGrip.pressed && !g_mGripEaten && onGun == MOD_BL) {
                // the barrel: take hold of it (a click under your fingers) - it comes off as you pull it away (above)
                g_blGrab = true; g_blGrabQ = hq; g_blGrabP = lh.grip.pos; g_mGripEaten = true;
                Buzz(0, 1500, 0.02);
                if (g_mLogs++ < 60) Log("Attachments: hand on the blaster barrel - pull it away to take it off");
                return;
            }
            if (onMod && eLGrip.pressed && !g_mGripEaten) {
                HoldFrom(gO, gX, gZ);                                      // from where it is on the gun: it doesn't jump
                g_mHeld = onGun; g_mPhase = MP_FREE; g_mS = 0.0f; g_mGripEaten = true; g_mBrace = false;
                g_mClear = false; g_mDry = false; g_mAtChest = false; g_mRet[onGun].on = false;
                Snd(g_cfg.sndAttachRelease);
                Buzz(0, 2500, 0.04); Buzz(1, 1500, 0.02);
                g_bare = true;                                             // (the barrel is on your chest: a bare core)
                if (BlasterEmpty() && onGun != MOD_BL) { KeepBare(onGun); return; }   // (the game won't hold an empty blaster)
                AskSwitch(1);
                g_mSwMod = onGun;
                if (g_mLogs++ < 60) Log("Attachments: %s module taken off the gun - switching the DC-17m to the blaster%s", kModName[onGun], Bare() ? " (the bare core)" : "");
                return;
            }
        } else g_mNearGun = false;
        // the nearest module on your chest (and a light tick as the hand reaches one) - only while one can go on the gun
        // (the bare core; the blaster itself without the barrel attachment). With the barrel or a module on it, one from
        // your chest would only bump it, so a squeeze there is left for a cell. (Placing them: always.)
        int best = -1; float bd = 1e9f;
        bool canGo = onGun < 0 || g_cfg.placeModules;
        const V3 palm = PalmT(0);
        for (int m = 0; canGo && m < MOD_N; ++m) {
            V3 O, X, Z;
            if (m == onGun || !ModuleCarried(m) || !ChestPose(m, O, X, Z)) continue;
            float d = fminf(ModBoxDist(m, lh.grip.pos, O, X, Z, nullptr, nullptr), ModBoxDist(m, palm, O, X, Z, nullptr, nullptr));
            if (d < g_cfg.moduleRadius && d < bd) { bd = d; best = m; }
        }
        static int wasNear = -1;
        if (best >= 0 && best != wasNear) ReachTick(0);
        wasNear = best;
        if (!eLGrip.pressed || g_mGripEaten || best < 0) return;
        V3 O, X, Z, q, c;
        ChestPose(best, O, X, Z);
        float d = ModBoxDist(best, lh.grip.pos, O, X, Z, &q, &c);
        if (d > 0.02f) {                                      // into the palm (it was a little way off)
            V3 Y = cross(Z, X), v = sub(q, c);
            V3 vw = add(add(mul(X, v.x), mul(Y, v.y)), mul(Z, v.z));
            O = add(O, mul(norm(vw), d - 0.02f));
        }
        HoldFrom(O, X, Z);
        g_mHeld = best; g_mPhase = MP_FREE; g_mGripEaten = true; g_mDry = false; g_mClear = true; g_mRet[best].on = false;
        g_mAtChest = true;                                    // (it starts at its spot: no tick until it comes back)
        Snd(g_cfg.sndGrab);
        Buzz(0, 3000, 0.035);
        if (g_mLogs++ < 60) Log("Attachments: %s module taken from your chest", kModName[best]);
        return;
    }

    int m = g_mHeld;
    g_mNearGun = true;                                                    // (no tick as a hold ends with the hand still there)
    if (g_mPhase == MP_PULL) {
        if (onGun != m) { g_mHeld = -1; g_mPhase = MP_NONE; g_mBrace = false; return; }   // the gun changed mode under it
        if (!eLGrip.down || !g_twoHanded) {                               // let go before it came off: it slides back on
            if (g_mS > 0.01f) { Snd(g_cfg.sndAttachEngage); Buzz(0, 1500, 0.015); Buzz(1, 1000, 0.012); }
            if (g_mLogs++ < 60) Log("Attachments: %s module let go before it came off - back on the gun", kModName[m]);
            g_mHeld = -1; g_mPhase = MP_NONE; g_mBrace = false;
            return;
        }
        float s = dot(sub(lh.grip.pos, gO), gX) - g_mA0;
        float own = dot(sub(lh.grip.pos, g_mBraceP), gX);
        g_mS = s < 0.0f ? 0.0f : s > S ? S : s;
        if (g_mS > g_mPullMax + 0.005f) { g_mPullMax = g_mS; g_mPullT = now; }
        if (now - g_mPullT > 0.4 && g_mS < 0.4f * S) {                     // stalled near the start: a grip shift, not a pull
            if (g_mS > 0.01f) { Snd(g_cfg.sndAttachEngage); Buzz(0, 1500, 0.015); Buzz(1, 1000, 0.012); }
            if (g_mLogs++ < 60) Log("Attachments: %s module pull stopped short - it clicks back on, the brace carries on", kModName[m]);
            g_mHeld = -1; g_mPhase = MP_NONE; g_mS = 0.0f;
            g_mA0 = dot(sub(lh.grip.pos, gO), gX); g_mBraceP = lh.grip.pos;  // measure any new pull from here
            return;
        }
        if (s > S && own > 0.5f * (S + kPullDead)) {                        // off the muzzle
            V3 O = add(gO, mul(gX, g_mS));
            HoldFrom(O, gX, gZ);
            g_mPhase = MP_FREE; g_mClear = false; g_mBrace = false; g_mGripEaten = true; g_mAtChest = false;
            Snd(g_cfg.sndAttachRelease);
            Buzz(0, 2500, 0.04); Buzz(1, 1500, 0.02);
            g_bare = true;                                                 // the barrel is on your chest: a bare core
            if (BlasterEmpty() && m != MOD_BL) { KeepBare(m); return; }    // (the game won't hold an empty blaster)
            AskSwitch(1);
            g_mSwMod = m;
            if (g_mLogs++ < 60) Log("Attachments: %s module pulled off - switching the DC-17m to the blaster%s", kModName[m], Bare() ? " (the bare core)" : "");
        }
        return;
    }
    if (g_mPhase == MP_RAIL && g_mSwGroup >= 2) return;                   // locked on, the game is switching
    // its own spot on your chest (its holster): a tick as the module (or the hand holding it) gets there
    if (g_mPhase == MP_FREE) {
        bool at = AtChestSpot(m);
        if (at && !g_mAtChest) Buzz(0, 900, 0.015);
        g_mAtChest = at;
    } else g_mAtChest = false;
    bool letGo = toggle ? eLGrip.pressed && !g_mGripEaten : !eLGrip.down;
    if (letGo) {
        V3 O, X, Z;
        if (g_mPhase == MP_RAIL) { O = add(gO, mul(gX, g_mS)); X = gX; Z = gZ; }
        else if (!HeldPose(O, X, Z)) { g_mHeld = -1; g_mPhase = MP_NONE; return; }
        LetGoOf(m, O, X, Z, g_mPhase == MP_FREE && g_mAtChest, g_mPhase == MP_FREE);
        return;
    }
    if (g_mSwGroup == 1) return;                                           // just pulled off: the game is switching to the blaster
    V3 hO, hX, hZ;
    if (!HeldPose(hO, hX, hZ)) return;
    bool bare = (g == 1 || KeptInHand()) && (!ModuleCarried(MOD_BL) || g_bare);   // nothing on the gun's rail (one at a time:
                                                                           // with the barrel an attachment, take it off first)
    V3 d = sub(hO, gO);
    float along = dot(d, gX), perp = len(sub(d, mul(gX, along)));
    float cX = dot(hX, gX), cZ = dot(hZ, gZ);
    if (g_mPhase == MP_FREE) {
        if (!g_mClear && (along > S + 0.05f || along < -0.03f || perp > 0.06f || cX < cosf(35.0f * kDeg))) g_mClear = true;
        bool lined = cX > cosf(30.0f * kDeg) && cZ > cosf(40.0f * kDeg) && perp < 0.05f && along > -0.01f && along < S + 0.05f;
        if (g_mClear && lined && !bare && g == 1 && m != MOD_BL) {
            // the gun still has its blaster barrel: the module bumps against it (one at a time - barrel off first)
            if (!g_mBlocked) {
                g_mBlocked = true;
                Snd(g_cfg.sndDry); Buzz(0, 500, 0.03); BuzzLater(0, 0.08, 500, 0.03);
                if (g_mLogs++ < 60) Log("Attachments: the %s module won't go on - take the blaster barrel off the gun first", kModName[m]);
            }
        } else if (!lined) g_mBlocked = false;
        if (g_mClear && bare && lined) {
            g_mPhase = MP_RAIL; g_mS = along < 0.0f ? 0.0f : along; g_mDry = false;
            Snd(g_cfg.sndAttachEngage);
            Buzz(0, 1400, 0.015); Buzz(1, 900, 0.012);
            if (g_mLogs++ < 60) Log("Attachments: %s module on the gun's rail", kModName[m]);
        }
    } else {                                                               // on the rail: slides along the gun
        if (!bare || perp > 0.08f || cX < cosf(50.0f * kDeg) || cZ < cosf(55.0f * kDeg) || along > S + 0.09f) {
            g_mPhase = MP_FREE; Buzz(0, 600, 0.01);
        } else {
            g_mS = along < 0.0f ? 0.0f : along;
            if (g_mS > 0.02f) g_mDry = false;
            if (g_mS <= 0.006f) Lock(m);
        }
    }
}

// The gun in your hand with the blaster's model: its module is coming off / off and the game hasn't switched yet.
bool Motion_HeldGunMesh(void** sm, void** skinsFrom)
{
    if (KeptInHand() && g_rm[1].sm) { *sm = g_rm[1].sm; *skinsFrom = g_rm[1].def; return true; }   // (kept: the bare core)
    if (g_mHeld < 0 || g_mHeld == MOD_BL || !g_rm[1].sm || !ModulesOn()) return false;
    if (CurGroup() != 2 + g_mHeld) return false;
    bool off = g_mPhase == MP_FREE || (g_mPhase == MP_PULL && g_mS > kPullShow);
    if (!off) return false;
    *sm = g_rm[1].sm; *skinsFrom = g_rm[1].def;
    return true;
}
// The DC-17m the game has out is drawn as the bare core (the blaster's model, its barrel left out): the barrel is off
// it, or a module is coming off it (the blaster's model is drawn then, and the barrel is on your chest).
static bool BareCoreDrawn()
{
    if (!BarrelModule() || !g_rm[1].sm || CurSlot() != SL_RIFLE) return false;
    void* sm = nullptr; void* sk = nullptr;
    if (Motion_HeldGunMesh(&sm, &sk)) return true;
    return CurGroup() == 1 && g_bare;
}
// The DC-17m on your back: the bare core, if it is.
static bool Module_BareRifle(int group)
{
    if (g_mKeep && group == g_mKeep) return BarrelModule() && g_rm[1].sm;   // (kept in a module's mode, its blaster empty)
    return group == 1 && Bare();
}
// ...kept in a module's mode with nothing on its core (its blaster empty): drawn with the blaster's model (as the bare core).
static bool Module_KeptModel(int group, void** sm, void** def)
{
    if (!g_mKeep || group != g_mKeep || !g_rm[1].sm) return false;
    *sm = g_rm[1].sm; *def = g_rm[1].def;
    return true;
}
// The modules are worn whenever the holsters show (and can only be taken with the DC-17m out).
static bool ModulesWorn() { return g_cfg.physicalAttachments && g_cfg.holsters && g_rm[1].sm && !Menu_IsOpen() && ModPartsReady(); }
// The DC-17m's mode: the one in your hand, or the one on your back.
static int RifleGroupNow()
{
    if (CurSlot() == SL_RIFLE) { int g = CurGroup(); if (g >= 1 && g <= 3) return g; }
    return g_slots[SL_RIFLE].weapon ? g_slots[SL_RIFLE].group : g_lastRifleGroup;
}
// Where module m is drawn on its own (tracking space), if it is: on your chest, in your hand, or sliding along the gun.
// (On the gun, locked, it is part of the gun's own model.)
static bool ModuleFrame(int m, V3& O, V3& X, V3& Z)
{
    if (!ModulesWorn() || !ModuleCarried(m)) return false;
    if (g_mHeld == m) {
        bool onRail = g_mPhase == MP_RAIL || (g_mPhase == MP_PULL && g_mS > kPullShow);
        V3 gO, gX, gY, gZ;
        if (onRail) {
            if (!ModulesOn() || !GunFrameT(gO, gX, gY, gZ)) return false;
            O = add(gO, mul(gX, g_mS)); X = gX; Z = gZ;
            return true;
        }
        return g_mPhase == MP_FREE && HeldPose(O, X, Z);
    }
    return !OnGunNow(m) && ChestPose(m, O, X, Z);
}
static int Module_Draws(HolsterDraw* out, int max)
{
    if (!ModulesWorn() || max <= 0) return 0;
    int n = 0;
    float ws = g_cfg.worldScale, k = ModK();
    for (int m = 0; m < MOD_N && n < max; ++m) {
        V3 O, X, Z;
        if (!ModuleFrame(m, O, X, Z)) continue;
        HolsterDraw& d = out[n++];
        int g = ModGroup(m);                                  // (the barrel: the blaster's own model, all but the barrel left out)
        d.sm = g_rm[g].sm; d.skinsFrom = g_rm[g].def;
        V3 P = ToWorldPos(O);
        d.loc.X = P.x; d.loc.Y = P.y; d.loc.Z = P.z;
        d.rot = RotFromAxes(ToWorldDir(X), ToWorldDir(Z));
        d.scale = k * ws;
        d.filter = m == MOD_BL ? 5 : 2 + m;
    }
    return n;
}
// The anti-armour launcher drawn on its own: its round goes with it (the anti-armour mode's own record).
// physical grenades (at the end of this file)
static void Grenade_Input(float dt);                // take / arm / throw - once per frame, before everything that uses a grip
static void Grenade_GameTick();                     // the grenades you carry (inventory) - every game tick
static void Grenade_Reset();                        // new level
static bool Grenade_Busy(int hand);                 // that hand holds a grenade (or its squeeze went to one)
static bool Grenade_InHand(int hand);
static bool Grenade_ButtonOK();                     // the left trigger may throw the game's way now
static int  Grenade_Draws(struct HolsterDraw* out, int max);
static bool Module_RoundPose(bool& separate, V3& O, V3& F, V3& R, V3& U, float& k)
{
    separate = false;
    if (!HolstersVisible()) return false;
    V3 mO, mX, mZ;
    if (!ModuleFrame(MOD_AA, mO, mX, mZ)) return false;
    separate = true;
    void* aw = g_rm[3].weapon;
    CellRec* c = nullptr;
    for (int i = 0; i < g_numCells; ++i) if (g_cells[i].weapon == aw) c = &g_cells[i];
    if (!aw || !c || !c->init || !c->in || !IsRound(c->kind)) return false;
    V3 Ow = ToWorldPos(mO), Xw = ToWorldDir(mX), Zw = ToWorldDir(mZ), Yw = cross(Zw, Xw);
    k = ModK() * g_cfg.worldScale;
    O = CellPoint(Ow, Xw, Yw, Zw, k, kRoundSeat[0], kRoundSeat[1], kRoundSeat[2]);
    F = norm(add(mul(Xw, 0.99985f), mul(Zw, kRoundDip)));
    R = norm(sub(Yw, mul(F, dot(Yw, F))));
    U = cross(F, R);
    return true;
}

// A one-line summary of what RCVR was doing, for the crash report (main.cpp). Plain reads of our own globals.
void Motion_CrashState(char* buf, int n)
{
    snprintf(buf, n, "level %s | controller '%s' | weapon '%s' | scripted %d | holster slot %d, gun out %d | module %d phase %d switch %d bare %d | cell %d | two-handed %d | scav droid %d",
             g_mapName, g_ctrlState, g_weaponName, (int)g_scriptedNow, g_inSlot[1], (int)g_rHold, g_mHeld, g_mPhase, g_mSwGroup, (int)g_bare,
             g_hcState, (int)g_twoHanded, Scav_Phase());
}

// ======================================================================== physical grenades
// The game's grenades are inventory weapons (ThermalDetonator, SonicDetonator, FlashBang, EMPGrenade), each with
// its own ammo. A throw is Weapon.ReleaseGrenade(): it fires the Pawn's CurrentGrenade's ammo, which spawns the
// projectile just in front of your eyes at the game's own speed and takes one off your ammo.
// Physical grenades hang on your chest on the gun-hand side, a 2 x 2 grid with one spot per type (one shown while
// you have any of that type). An empty hand takes one; that hand's trigger arms it; letting go throws it: RCVR sets CurrentGrenade
// to that type, calls ReleaseGrenade itself, catches the projectile the game spawns (ue2.cpp), sweeps it from where
// the game put it to your hand (Move: it stops at a wall) and gives it your hand's speed and direction. Fuse,
// bounces, sticking, damage, ammo and how enemies react stay the game's. Let go of an unarmed one and it goes back.
enum { GT_THERMAL, GT_SONIC, GT_FLASH, GT_EMP, GT_N };
static const char* const kGrenCls[GT_N]  = { "ThermalDetonator", "SonicDetonator", "FlashBang", "EMPGrenade" };
static const char* const kGrenName[GT_N] = { "thermal detonator", "sonic detonator", "flash bang", "EMP grenade" };
struct GrenType { void* weapon; int count; void* projCls; void* sm; void* def; float ds, fuse; bool box; float mn[3], mx[3]; };
static GrenType g_gt[GT_N];
struct GrenHand { int type; bool armed; double armT, nextTick; bool gripEaten, trigEaten; int nearT; };
static GrenHand g_gh[2] = { { -1, false, 0.0, 0.0, false, false, -1 }, { -1, false, 0.0, 0.0, false, false, -1 } };
struct GRet { bool on; double t0; V3 C, X, Z; bool sounded; };
static GRet   g_gret[GT_N];                    // a grenade flying back to its spot
struct VelSample { double t; V3 v; };
static VelSample g_vh[2][24];                  // each hand's recent speeds (tracking space, m/s), for the throw
static int    g_vhPos[2] = { 0, 0 };
static int    g_gLogs = 0;
static int    g_offCurGren = -2, g_offProjClass = -2, g_offFuse = -2, g_offVel = -2;
struct GPend { bool on; int t; V3 C, X, Z, v; double fuseLeft; };
static GPend  g_gpend[2];                      // let go this frame: thrown in the next game tick (spawning stays in
                                               // the game's own tick, not in the middle of drawing a frame)
static int GrenPending(int t) { return (g_gpend[0].on && g_gpend[0].t == t) + (g_gpend[1].on && g_gpend[1].t == t); }

static bool Grenade_InHand(int h) { return g_gh[h].type >= 0; }
static bool Grenade_Busy(int h)   { return g_gh[h].type >= 0 || g_gh[h].gripEaten; }
static bool Grenade_ButtonOK()    { return !g_cfg.physicalGrenades || (g_cfg.grenadeButton && g_gh[0].type < 0 && !g_gh[0].trigEaten); }
static void Grenade_Reset()
{
    for (int h = 0; h < 2; ++h) { g_gh[h].type = -1; g_gh[h].armed = false; g_gh[h].nearT = -1; g_gpend[h].on = false; }
    memset(g_gt, 0, sizeof(g_gt)); memset(g_gret, 0, sizeof(g_gret));
}
static bool GrenadesOn()
{
    if (!g_cfg.physicalGrenades || !g_cfg.hands || !g_cfg.thirdPersonWeapon || !Motion_Active() || VR_InScreenMode() ||
        g_scriptedNow || g_calib || Menu_IsOpen()) return false;
    if (g_ctrlState[0] && !strstr(g_ctrlState, "Walking")) return false;     // turret, panel, healing...
    return HO() != nullptr;
}
// The StaticMesh's bounding box (the same FBox BBoxFromMesh reads, without its gun-shape checks).
static bool MeshBox(void* sm, float mn[3], float mx[3])
{
    if (!sm || IsBadReadPtr(sm, 0x80)) return false;
    for (int off = 0x20; off <= 0x60; off += 4) {
        const float* b = (const float*)((uint8_t*)sm + off);
        bool ok = true;
        for (int k = 0; k < 6; ++k) if (!(b[k] == b[k]) || fabsf(b[k]) > 2000.0f) ok = false;
        if (!ok || b[3] - b[0] < 0.5f || b[4] - b[1] < 0.5f || b[5] - b[2] < 0.5f) continue;
        if ((*((const uint8_t*)sm + off + 24) & 1) == 0) continue;           // FBox::IsValid
        for (int k = 0; k < 3; ++k) { mn[k] = b[k]; mx[k] = b[3 + k]; }
        return true;
    }
    return false;
}

// The grenades you carry: the four types in your inventory, their ammo, and how their projectile looks.
static void Grenade_Scan()
{
    HOffs* o = HO(); void* pawn = g_viewActor;
    if (!o || !pawn || IsBadReadPtr((uint8_t*)pawn + o->inv, 4)) return;
    if (g_offProjClass == -2) {
        auto ok = [](int v) { return (v >= 0x28 && v < 0x2000) ? v : -1; };
        g_offProjClass = ok(UE2_PropOffsetIn("Ammunition", "ProjectileClass"));
        g_offFuse      = ok(UE2_PropOffsetIn("CTProjExplosive", "FuseTime"));
        g_offCurGren   = ok(UE2_PropOffsetIn("Pawn", "CurrentGrenade"));
        g_offVel       = ok(UE2_PropOffsetIn("Actor", "Velocity"));
        Log("Grenades: Ammunition.ProjectileClass +0x%X, CTProjExplosive.FuseTime +0x%X, Pawn.CurrentGrenade +0x%X, Actor.Velocity +0x%X%s",
            g_offProjClass, g_offFuse, g_offCurGren, g_offVel,
            (g_offCurGren < 0 || g_offVel < 0) ? " - physical grenades can't throw" : "");
    }
    void* found[GT_N] = {}; int cnt[GT_N] = {};
    void* inv = *(void**)((uint8_t*)pawn + o->inv);
    for (int n = 0; inv && n < 64; ++n) {
        if (IsBadReadPtr(inv, 0x300)) break;
        char cn[64] = "";
        if (UE2_ClassName(inv, cn, sizeof(cn)))
            for (int t = 0; t < GT_N; ++t)
                if (!found[t] && _stricmp(cn, kGrenCls[t]) == 0) { found[t] = inv; int c = AmmoTotal(inv); cnt[t] = c < 0 ? 0 : c; }
        inv = *(void**)((uint8_t*)inv + o->inv);
    }
    bool changed = false;
    for (int t = 0; t < GT_N; ++t) {
        GrenType& g = g_gt[t];
        if (found[t] && found[t] != g.weapon) {
            void* ammo = *(void**)((uint8_t*)found[t] + kOffAmmoType);
            void* pc = (ammo && g_offProjClass > 0 && !IsBadReadPtr((uint8_t*)ammo + g_offProjClass, 4)) ? *(void**)((uint8_t*)ammo + g_offProjClass) : nullptr;
            g.projCls = pc;
            g.def = pc ? UE2_DefaultObject(pc) : nullptr;
            g.sm = (g.def && !IsBadReadPtr((uint8_t*)g.def + o->sm, 4)) ? *(void**)((uint8_t*)g.def + o->sm) : nullptr;
            int ds = UE2_DrawScaleOffset(); if (ds < 0x28 || ds > 0x1000) ds = o->ds;
            g.ds = (g.def && ds > 0 && !IsBadReadPtr((uint8_t*)g.def + ds, 4)) ? *(float*)((uint8_t*)g.def + ds) : 1.0f;
            if (!(g.ds > 0.01f && g.ds < 20.0f)) g.ds = 1.0f;
            g.fuse = (g.def && g_offFuse > 0 && !IsBadReadPtr((uint8_t*)g.def + g_offFuse, 4)) ? *(float*)((uint8_t*)g.def + g_offFuse) : 0.0f;
            if (!(g.fuse >= 0.0f && g.fuse < 60.0f)) g.fuse = 0.0f;
            g.box = MeshBox(g.sm, g.mn, g.mx);
            const char* pn = UE2_ObjName(pc); const char* mn = UE2_ObjName(g.sm);
            if (g_gLogs++ < 40)
                Log("Grenades: %s - projectile %s, model %s (%.1f cm across in your hand), fuse %.1f s", kGrenName[t], pn ? pn : "?", mn ? mn : "none",
                    g.box ? (g.mx[0] - g.mn[0]) * ModK() * g.ds * 100.0f : 0.0f, g.fuse);
        }
        if (found[t] != g.weapon || cnt[t] != g.count) changed = true;
        g.weapon = found[t]; g.count = cnt[t];
    }
    static int clogs = 0;
    if (changed && clogs++ < 40)
        Log("Grenades: carrying %d thermal, %d sonic, %d flash, %d EMP", g_gt[0].count, g_gt[1].count, g_gt[2].count, g_gt[3].count);
}
static bool Grenade_Spawn(int t, V3 C, V3 X, V3 Z, V3 v, double fuseLeft);
static void Grenade_GameTick()
{
    for (int h = 0; h < 2; ++h) {                                      // the throws made since the last tick
        GPend& p = g_gpend[h];
        if (!p.on) continue;
        p.on = false;
        if (!Grenade_Spawn(p.t, p.C, p.X, p.Z, p.v, p.fuseLeft)) {     // couldn't: it goes back to its spot
            GRet& r = g_gret[p.t]; r.on = true; r.t0 = NowSec(); r.C = p.C; r.X = p.X; r.Z = p.Z; r.sounded = false;
        }
    }
    if (!g_cfg.physicalGrenades) return;
    static DWORD next = 0;
    DWORD now = GetTickCount();
    if (now < next) return;
    next = now + 250;
    Grenade_Scan();
}

// A grenade's spot on your chest (tracking space): its centre and axes (X forward, Z up). (k > 0: a little behind
// it - unused now that each spot shows one.)
static bool GrenSpot(int t, int k, V3& C, V3& X, V3& Z)
{
    Pose H;
    if (!g_hsYawInit || !HeadPose(H)) return false;
    V3 N = sub(sub(H.pos, mul(H.U, 0.075f)), mul(H.F, 0.08f));         // base of the skull (as the modules)
    float c = cosf(g_hsYaw), sn = sinf(g_hsYaw);
    V3 fwd = v3(c, sn, 0), right = v3(-sn, c, 0), up = v3(0, 0, 1);
    float side = g_cfg.leftHanded ? -1.0f : 1.0f;                       // the gun hand's side
    float sp = g_cfg.grenadeSpacing;
    float col = (t & 1) ? 0.5f : -0.5f, row = (t & 2) ? -0.5f : 0.5f;   // thermal: inner top, sonic: outer top,
                                                                         // flash: inner bottom, EMP: outer bottom
    C = add(N, add(add(mul(fwd, g_cfg.chestFwd + 0.01f - 0.014f * k), mul(right, side * (g_cfg.grenadeSide + sp * col + 0.016f * k))),
                   mul(up, -g_cfg.grenadeDown + sp * row - 0.010f * k)));
    X = fwd; Z = up;
    return true;
}
// The glove's frame (tracking space), as the hand is drawn: origin P, fingers F, thumb side T, back of the hand B.
static bool GloveFrameT(int h, V3& P, V3& F, V3& T, V3& B)
{
    Hand& hd = g_hand[h];
    if (!hd.grip.valid || !hd.aim.valid) return false;
    bool left = (h == 0) != g_cfg.leftHanded;
    V3 hF = hd.aim.F, hR = hd.aim.R, hU = hd.aim.U;
    float sgn = left ? -1.0f : 1.0f;
    if (g_cfg.handPitch) { hF = RotAxis(hF, hR, g_cfg.handPitch * kDeg); hU = RotAxis(hU, hR, g_cfg.handPitch * kDeg); }
    if (g_cfg.handYaw)   { hF = RotAxis(hF, hU, sgn * g_cfg.handYaw * kDeg); hR = RotAxis(hR, hU, sgn * g_cfg.handYaw * kDeg); }
    if (g_cfg.handRoll)  { hR = RotAxis(hR, hF, sgn * g_cfg.handRoll * kDeg); hU = RotAxis(hU, hF, sgn * g_cfg.handRoll * kDeg); }
    B = left ? mul(hR, -1.0f) : hR;
    P = add(hd.grip.pos, add(add(mul(hF, g_cfg.handOffsetFwd), mul(B, g_cfg.handOffsetOut)), mul(hU, g_cfg.handOffsetUp)));
    F = hF; T = hU;
    return true;
}
// A grenade in hand h: in the palm, fingers round it, its top (the button) towards your thumb.
static bool HandGrenPose(int h, int t, V3& C, V3& X, V3& Z)
{
    V3 P, F, T, B;
    if (!GloveFrameT(h, P, F, T, B)) return false;
    const GrenType& g = g_gt[t];
    float ms = g_cfg.handScale * Hands_UnitMetres() * HandDrawScale(h);  // metres per glove unit (at the hand's size)
    float r = (g.box ? 0.5f * (g.mx[0] - g.mn[0]) * g.ds : 6.0f) * ModK();   // its radius (metres)
    // glove coordinates (x fingers, y pinky side, z back of the hand): palm centre (6.6, -0.4, -1.9), the grenade
    // sunk most of its radius below it
    C = add(P, add(mul(add(add(mul(F, 6.6f), mul(T, 0.4f)), mul(B, -1.9f)), ms), mul(B, -0.85f * r)));
    Z = norm(add(T, mul(F, 0.35f)));
    X = norm(sub(F, mul(Z, dot(F, Z))));
    return true;
}
static void GrenPut(HolsterDraw& d, const GrenType& g, V3 C, V3 X, V3 Z)
{
    float k = ModK() * g.ds;                                             // metres per model unit
    V3 Y = cross(Z, X);
    V3 mid = g.box ? v3((g.mn[0] + g.mx[0]) * 0.5f, (g.mn[1] + g.mx[1]) * 0.5f, (g.mn[2] + g.mx[2]) * 0.5f) : v3(0, 0, 0);
    V3 O = sub(C, mul(add(add(mul(X, mid.x), mul(Y, mid.y)), mul(Z, mid.z)), k));
    V3 P = ToWorldPos(O);
    d.loc.X = P.x; d.loc.Y = P.y; d.loc.Z = P.z;
    d.rot = RotFromAxes(ToWorldDir(X), ToWorldDir(Z));
    d.scale = k * g_cfg.worldScale;
    d.sm = g.sm; d.skinsFrom = g.def; d.filter = 0;
}
static int Grenade_Draws(HolsterDraw* out, int max)
{
    if (!GrenadesOn() || max <= 0) return 0;
    int n = 0;
    double now = NowSec();
    for (int t = 0; t < GT_N && n < max; ++t) {
        const GrenType& g = g_gt[t];
        if (!g.weapon || !g.sm) continue;
        int inHand = (g_gh[0].type == t) + (g_gh[1].type == t) + GrenPending(t);
        int shown = g.count - inHand; if (shown > 1) shown = 1;         // one per spot (it's gone with the last one)
        for (int i = shown - 1; i >= 0 && n < max; --i) {               // the back ones first
            V3 C, X, Z;
            if (!GrenSpot(t, i, C, X, Z)) break;
            const GRet& r = g_gret[t];
            if (i == 0 && r.on) {                                       // still flying back from your hand
                float e = (float)((now - r.t0) / kRetDur);
                if (e >= 0.0f && e < 1.0f) {
                    e = 1.0f - (1.0f - e) * (1.0f - e);
                    V3 x = add(mul(r.X, 1 - e), mul(X, e)), z = add(mul(r.Z, 1 - e), mul(Z, e));
                    if (len(x) > 0.2f && len(z) > 0.2f) {
                        C = add(mul(r.C, 1 - e), mul(C, e));
                        X = norm(x); Z = norm(sub(z, mul(X, dot(z, X))));
                    }
                }
            }
            GrenPut(out[n++], g, C, X, Z);
        }
        for (int h = 0; h < 2 && n < max; ++h)
            if (g_gh[h].type == t) { V3 C, X, Z; if (HandGrenPose(h, t, C, X, Z)) GrenPut(out[n++], g, C, X, Z); }
    }
    return n;
}

// The hand's speed as it lets go: the fastest moment of the last 90 ms (a throw slows as the fingers open).
static V3 ThrowVelT(int h)
{
    double now = NowSec(); V3 best = v3(0, 0, 0); float bs = -1.0f;
    for (int i = 0; i < 24; ++i) {
        const VelSample& s = g_vh[h][i];
        if (now - s.t > 0.09) continue;
        float sp = len(s.v);
        if (sp > bs) { bs = sp; best = s.v; }
    }
    return best;
}
// The game throws grenade type t (ReleaseGrenade); the grenade it spawns is moved to C (its centre, tracking space,
// axes X/Z) and given velocity v (tracking space, m/s, before the strength factor). fuseLeft >= 0: the fuse is set to
// that (cooking); otherwise the game's own fuse runs from now.
static bool Grenade_Spawn(int t, V3 C, V3 X, V3 Z, V3 v, double fuseLeft)
{
    GrenType& g = g_gt[t];
    void* pawn = g_viewActor; void* pw = PawnWeapon();
    if (!g.weapon || g.count <= 0 || !pawn || !pw || g_offCurGren < 0 || IsBadReadPtr((uint8_t*)pawn + g_offCurGren, 4)) {
        if (g_gLogs++ < 40) Log("Grenades: can't throw the %s (%s)", kGrenName[t], !g.weapon || g.count <= 0 ? "none left" : !pw ? "no weapon out" : "CurrentGrenade not found");
        return false;
    }
    static int offOwner = -2;
    if (offOwner == -2) { offOwner = UE2_PropOffsetIn("Actor", "Owner"); if (offOwner < 0x28 || offOwner > 0x1000) offOwner = -1; }
    if (offOwner < 0 || IsBadReadPtr((uint8_t*)g.weapon + offOwner, 4) || *(void**)((uint8_t*)g.weapon + offOwner) != pawn) {
        if (g_gLogs++ < 40) Log("Grenades: the %s isn't yours right now (its owner isn't your body) - not thrown", kGrenName[t]);
        return false;                                                    // (never write into something that isn't your pawn)
    }
    *(void**)((uint8_t*)pawn + g_offCurGren) = g.weapon;               // the type the game's throw uses
    uint8_t parms[64] = {};
    UE2_CaptureSpawnsBegin();
    bool ok = UE2_CallFunction(pw, "ReleaseGrenade", parms);
    void* proj = UE2_CaptureSpawnsEnd();
    if (!ok) { if (g_gLogs++ < 40) Log("Grenades: Weapon.ReleaseGrenade not found - can't throw"); return false; }
    --g.count;                                                           // (the next inventory scan reads the game's count)
    if (!proj) {
        if (g_gLogs++ < 40) Log("Grenades: the game threw the %s, but its grenade wasn't caught - it flew the game's way", kGrenName[t]);
        return true;
    }
    {   // the real fuse: the game sets the grenade's timer to its FuseTime as it spawns (the class default read
        // earlier can be off) - learnt here for cooking
        static int offTR = -2;
        if (offTR == -2) { offTR = UE2_PropOffsetIn("Actor", "TimerRate"); if (offTR < 0x28 || offTR > 0x1000) offTR = -1; }
        float tr = (offTR > 0 && !IsBadReadPtr((uint8_t*)proj + offTR, 4)) ? *(float*)((uint8_t*)proj + offTR) : -1.0f;
        if (tr >= 0.0f && tr < 60.0f && fabsf(tr - g.fuse) > 0.01f) {
            if (g_gLogs++ < 60) Log("Grenades: %s - its fuse as the game sets it is %.1f s (not %.1f)", kGrenName[t], tr, g.fuse);
            if (fuseLeft >= 0.0) fuseLeft += tr - g.fuse;                // (cooked: what's left of the real fuse)
            g.fuse = tr;
        }
    }
    float ws = g_cfg.worldScale, k = ModK() * g.ds;
    V3 Y = cross(Z, X);
    V3 mid = g.box ? v3((g.mn[0] + g.mx[0]) * 0.5f, (g.mn[1] + g.mx[1]) * 0.5f, (g.mn[2] + g.mx[2]) * 0.5f) : v3(0, 0, 0);
    V3 Pw = ToWorldPos(sub(C, mul(add(add(mul(X, mid.x), mul(Y, mid.y)), mul(Z, mid.z)), k)));
    int lo, ro; bool placed = false;
    bool pwOk = Pw.x == Pw.x && Pw.y == Pw.y && Pw.z == Pw.z && fabsf(Pw.x) < 1e7f && fabsf(Pw.y) < 1e7f && fabsf(Pw.z) < 1e7f;
    if (pwOk && UE2_ActorOffsets(lo, ro) && !IsBadReadPtr((uint8_t*)proj + lo, 12)) {
        FVector cur = *(FVector*)((uint8_t*)proj + lo);
        struct { FVector d; int ret; uint8_t pad[16]; } mv = {};
        mv.d.X = Pw.x - cur.X; mv.d.Y = Pw.y - cur.Y; mv.d.Z = Pw.z - cur.Z;
        placed = UE2_CallFunction(proj, "Move", &mv);                     // swept: stops at a wall
        if (!placed) {
            struct { FVector l; int ret; uint8_t pad[16]; } sl = {};
            sl.l.X = Pw.x; sl.l.Y = Pw.y; sl.l.Z = Pw.z;
            placed = UE2_CallFunction(proj, "SetLocation", &sl);
        }
    }
    { struct { FRotator r; int ret; uint8_t pad[16]; } sr = {}; sr.r = RotFromAxes(ToWorldDir(X), ToWorldDir(Z)); UE2_CallFunction(proj, "SetRotation", &sr); }
    if (k * ws > 1e-4f && k * ws < 1000.0f) { struct { float s; uint8_t pad[16]; } sd = {}; sd.s = k * ws; UE2_CallFunction(proj, "SetDrawScale", &sd); }   // as big as in your hand
    V3 vw = mul(ToWorldDir(v), ws * g_cfg.grenadeThrowScale);
    float sp = len(vw);
    if (!(sp < 1e30f)) { vw = v3(0, 0, 0); sp = 0.0f; }                   // a bad pose (NaN, infinite): drop it rather than send it
    if (sp > 3000.0f) { vw = mul(vw, 3000.0f / sp); sp = 3000.0f; }      // the game's top speed for grenades
    if (g_offVel > 0) { FVector* pv = (FVector*)((uint8_t*)proj + g_offVel); pv->X = vw.x; pv->Y = vw.y; pv->Z = vw.z; }
    if (fuseLeft >= 0.0) {
        struct { float r; int loop; uint8_t pad[16]; } st = {}; st.r = (float)(fuseLeft < 0.02 ? 0.02 : fuseLeft);
        UE2_CallFunction(proj, "SetTimer", &st);
    }
    if (g_gLogs++ < 60)
        Log("Grenades: %s thrown at %.1f m/s%s%s", kGrenName[t], sp / ws, placed ? " from your hand" : " (from the game's spot - couldn't move it to your hand)",
            fuseLeft >= 0.0 ? " (cooked)" : "");
    return true;
}
static void GoHome(int h)
{
    GrenHand& gh = g_gh[h]; int t = gh.type;
    if (t >= 0) {
        V3 C, X, Z;
        if (HandGrenPose(h, t, C, X, Z)) { GRet& r = g_gret[t]; r.on = true; r.t0 = NowSec(); r.C = C; r.X = X; r.Z = Z; r.sounded = false; }
        Buzz(h, 1200, 0.015);
    }
    gh.type = -1; gh.armed = false;
}
static bool GrenHandFree(int h)
{
    if (Scav_HandBusy(h)) return false;                                 // holding a droid (or just let go of one)
    if (h == 0) return !g_twoHanded && !Reload_HandBusy() && !Module_Busy() && !g_lHold;
    return g_cfg.holsters && Holster_On() && !g_rHold && !g_rWant;      // gun hand: only with its gun in the holster
}
static void Grenade_Input(float)
{
    double now = NowSec();
    for (int h = 0; h < 2; ++h) {                                      // hand speeds, for the throw
        const Hand& hd = g_hand[h];
        if (hd.velValid) { VelSample& s = g_vh[h][g_vhPos[h]++ % 24]; s.t = now; s.v = hd.vel; }
    }
    Edge* grip[2] = { &eLGrip, &eRGrip };
    Edge* trig[2] = { &eLTrig, &eRTrig };
    for (int h = 0; h < 2; ++h) {
        if (!grip[h]->down) g_gh[h].gripEaten = false;
        if (!trig[h]->down) g_gh[h].trigEaten = false;
    }
    for (int t = 0; t < GT_N; ++t) {                                   // one reaching its spot: a soft clack
        GRet& r = g_gret[t];
        if (r.on && !r.sounded && now - r.t0 >= kRetDur) { r.sounded = true; Snd(g_cfg.sndHolster); }
        if (r.on && now - r.t0 > kRetDur + 0.3) r.on = false;
    }
    bool on = GrenadesOn();
    bool toggle = g_cfg.gripMode == 1;
    for (int h = 0; h < 2; ++h) {
        GrenHand& gh = g_gh[h];
        if (gh.type >= 0) {
            int t = gh.type;
            if (!on || !g_gt[t].weapon || g_gt[t].count <= 0) { GoHome(h); continue; }
            if (trig[h]->pressed) {                                    // the trigger arms it (and, without cooking, disarms it)
                gh.trigEaten = true;
                if (!gh.armed) {
                    gh.armed = true; gh.armT = now; gh.nextTick = now + 0.5;
                    Snd(g_cfg.sndGrenArm); Buzz(h, 2500, 0.03);
                    if (g_gLogs++ < 60) Log("Grenades: %s armed%s", kGrenName[t], g_cfg.grenadeCook && g_gt[t].fuse > 0 ? " - the fuse is running" : "");
                } else if (!g_cfg.grenadeCook) {
                    gh.armed = false; Buzz(h, 900, 0.02); BuzzLater(h, 0.07, 900, 0.02);
                    if (g_gLogs++ < 60) Log("Grenades: %s made safe again", kGrenName[t]);
                }
            }
            bool cooking = gh.armed && g_cfg.grenadeCook && g_gt[t].fuse > 0.0f;
            double left = cooking ? g_gt[t].fuse - (now - gh.armT) : 9.0;
            if (gh.armed && now >= gh.nextTick) { Buzz(h, 1500, 0.01); gh.nextTick = now + (left < 1.0 ? 0.15 : 0.5); }
            if (cooking && left <= 0.0) {                              // cooked off in your hand
                V3 C, X, Z;
                if (HandGrenPose(h, t, C, X, Z)) { GPend& p = g_gpend[h]; p.on = true; p.t = t; p.C = C; p.X = X; p.Z = Z; p.v = v3(0, 0, 0); p.fuseLeft = 0.02; }
                if (g_gLogs++ < 60) Log("Grenades: held the %s too long - it went off in your hand", kGrenName[t]);
                gh.type = -1; gh.armed = false;
                continue;
            }
            bool letGo = toggle ? (grip[h]->pressed && !gh.gripEaten) : !grip[h]->down;
            if (!letGo) continue;
            if (toggle) gh.gripEaten = true;                           // (that squeeze isn't for anything else)
            if (gh.armed || !g_cfg.grenadeArmTrigger) {
                V3 C, X, Z;
                bool pose = HandGrenPose(h, t, C, X, Z);
                double fuseLeft = cooking ? left : -1.0;
                if (pose && !g_gpend[h].on) {
                    GPend& p = g_gpend[h]; p.on = true; p.t = t; p.C = C; p.X = X; p.Z = Z; p.v = ThrowVelT(h); p.fuseLeft = fuseLeft;
                    gh.type = -1; gh.armed = false;
                    Snd(g_cfg.sndGrenThrow); Buzz(h, 3000, 0.05);
                } else GoHome(h);
            } else {
                GoHome(h);
                if (g_gLogs++ < 60) Log("Grenades: %s let go unarmed - back on your chest", kGrenName[t]);
            }
            continue;
        }
        // an empty hand reaching a grenade
        if (!on || !GrenHandFree(h) || !g_hand[h].grip.valid) { gh.nearT = -1; continue; }
        if (h == 0 && Reload_AmmoFirst(g_hand[0].grip.pos)) { gh.nearT = -1; continue; }   // (reloading: that squeeze is for ammo)
        const V3 palm = PalmT(h);
        int best = -1; float bd = 1e9f;
        for (int t = 0; t < GT_N; ++t) {
            const GrenType& g = g_gt[t];
            int avail = g.count - (g_gh[0].type == t) - (g_gh[1].type == t) - GrenPending(t);
            if (!g.weapon || !g.sm || avail <= 0) continue;
            V3 C, X, Z;
            if (!GrenSpot(t, 0, C, X, Z)) continue;
            float d = fminf(len(sub(g_hand[h].grip.pos, C)), len(sub(palm, C)));
            if (d < g_cfg.grenadeRadius && d < bd) { bd = d; best = t; }
        }
        if (best != gh.nearT) { if (best >= 0) ReachTick(h); gh.nearT = best; }
        if (best < 0 || !grip[h]->pressed || gh.gripEaten) continue;
        gh.type = best; gh.armed = false; gh.gripEaten = true;
        g_gret[best].on = false;
        Snd(g_cfg.sndGrab); Buzz(h, 3000, 0.035);
        if (g_gLogs++ < 60) Log("Grenades: %s taken (%s hand, %d left)", kGrenName[best], h == 0 ? "free" : "gun", g_gt[best].count - 1);
    }
}

// ------------------------------------------------------------------ true sniper scope
// The DC-17m in sniper mode: bring the scope up to your eye and it shows the magnified view in front of the gun -
// drawn by the engine itself from the scope's front lens (vr.cpp: one more pass of the frame, with a narrow field
// of view), in the game's own sniper style (scope.cpp), on the eyepiece as an image at infinity like a real scope.
// It converges on what the barrel points at, so the reticle is where the shot lands. While you look through it the
// right stick (up/down) changes the zoom - the game's two sniper zoom levels - and your crosshair steps aside.
static const float kScEyeX = 6.45f, kScEyeZ = 16.11f;      // the eyepiece, just behind the rear lens (model units)
static const float kScObjX = 39.20f, kScObjZ = 16.40f;     // just in front of the front lens
static const float kScLensR = 3.30f;                        // the lens' radius
static bool   g_scEng = false;             // an eye is at the scope
static float  g_scFade = 0.0f;             // the view fading in / out on the lens
static int    g_scZoom = 0;                // zoom level (index)
static float  g_scConv = 0.0f;             // world units down the barrel the scope converges on (smoothed)
static DWORD  g_scUpdMs = 0;
static int    g_scLogs = 0;

static float Scope_Field() { return g_cfg.scopeField < 8.0f ? 8.0f : g_cfg.scopeField > 40.0f ? 40.0f : g_cfg.scopeField; }
float Motion_ScopeFieldTan() { return tanf(Scope_Field() * 0.5f * kDeg); }

static bool Scope_Sniper()
{
    if (!g_cfg.scope || !Motion_Active() || g_calib || Menu_IsOpen() || VR_InScreenMode() || g_scriptedNow) return false;
    if (!g_weaponName[0] || !strstr(g_weaponName, "DC17mSniper") || !g_weaponActor || GetTickCount() - g_weaponSeenMs > 500) return false;
    if (!Holster_GunOut()) return false;
    void* sm = nullptr; void* sk = nullptr;
    if (Motion_HeldGunMesh(&sm, &sk)) return false;            // the module is coming off: it's the bare blaster now
    return true;
}
// The scope in tracking space: eyepiece and front lens centres, the gun's axes, metres per model unit.
static bool ScopeFrameT(V3& E, V3& Ob, V3& X, V3& Y, V3& Z, float& km)
{
    V3 O;
    if (!GunFrameT(O, X, Y, Z)) return false;
    WeaponCfg* w = GetWeaponCfg(g_weaponName);
    km = w->scale * g_gameDS / g_cfg.worldScale;              // as drawn
    if (!(km > 1e-5f && km < 1.0f)) return false;
    E  = add(O, mul(add(mul(X, kScEyeX), mul(Z, kScEyeZ)), km));
    Ob = add(O, mul(add(mul(X, kScObjX), mul(Z, kScObjZ)), km));
    return true;
}

// Magnifications: the game's zoom levels for this weapon (Weapon.ZoomFOVs, against its normal 85 degree view),
// unless set in rcvr.ini.
static int Scope_Mags(float m[4])
{
    int n = 0;
    if (g_cfg.scopeZoom1 > 1.0f) {
        m[n++] = g_cfg.scopeZoom1;
        if (g_cfg.scopeZoom2 > g_cfg.scopeZoom1) m[n++] = g_cfg.scopeZoom2;
        return n;
    }
    static int oF = -2, oN = -2;
    if (oF == -2) {
        oF = UE2_PropOffsetIn("Weapon", "ZoomFOVs"); oN = UE2_PropOffsetIn("Weapon", "NumZoomFOVs");
        if (oF < 0x28 || oF > 0x2000) oF = -1;
        if (oN < 0x28 || oN > 0x2000) oN = -1;
    }
    uint8_t* w = (uint8_t*)g_weaponActor;
    if (oF > 0 && oN > 0 && w && !IsBadReadPtr(w + oF, 16) && !IsBadReadPtr(w + oN, 4)) {
        int cnt = *(int*)(w + oN);
        if (cnt > 4) cnt = 4;
        const float* f = (const float*)(w + oF);
        for (int i = 0; i < cnt; ++i) {
            if (!(f[i] > 0.5f && f[i] < 80.0f)) continue;
            float M = tanf(42.5f * kDeg) / tanf(f[i] * 0.5f * kDeg);
            if (M < 1.5f) M = 1.5f; if (M > 25.0f) M = 25.0f;
            int j = n;
            bool dup = false;
            for (int k = 0; k < n; ++k) if (fabsf(m[k] - M) < 0.2f) dup = true;
            if (dup) continue;
            while (j > 0 && m[j - 1] > M) { m[j] = m[j - 1]; --j; }
            m[j] = M; ++n;
        }
    }
    if (!n) { m[0] = 3.0f; m[1] = 8.0f; n = 2; }
    static float logged[4]; static int loggedN = -1;
    if (n != loggedN || memcmp(logged, m, sizeof(float) * n) != 0) {
        loggedN = n; memcpy(logged, m, sizeof(float) * n);
        if (n == 1) Log("Scope: magnification %.1fx", m[0]);
        else Log("Scope: magnifications %.1fx / %.1fx%s", m[0], m[1], g_cfg.scopeZoom1 > 1.0f ? " (rcvr.ini)" : " (the game's zoom levels)");
    }
    return n;
}

// How far the shot has recharged (Weapon.NextShotTime against the level's clock and ShotDelay).
static float Scope_Recharge()
{
    static int oNext = -2, oDelay = -2, oLevel = -2, oTime = -2;
    if (oNext == -2) {
        oNext = UE2_PropOffsetIn("Weapon", "NextShotTime"); oDelay = UE2_PropOffsetIn("Weapon", "ShotDelay");
        oLevel = UE2_PropOffsetIn("Actor", "Level");          oTime = UE2_PropOffsetIn("LevelInfo", "TimeSeconds");
        Log("Scope: recharge from Weapon.NextShotTime +0x%X / ShotDelay +0x%X, Actor.Level +0x%X, LevelInfo.TimeSeconds +0x%X",
            oNext, oDelay, oLevel, oTime);
    }
    uint8_t* w = (uint8_t*)g_weaponActor;
    if (oNext < 0x28 || oDelay < 0x28 || oLevel < 0x28 || oTime < 0x28 || !w) return 1.0f;
    if (IsBadReadPtr(w + oNext, 4) || IsBadReadPtr(w + oDelay, 4) || IsBadReadPtr(w + oLevel, 4)) return 1.0f;
    uint8_t* lvl = *(uint8_t**)(w + oLevel);
    if (!lvl || IsBadReadPtr(lvl + oTime, 4)) return 1.0f;
    float next = *(float*)(w + oNext), delay = *(float*)(w + oDelay), now = *(float*)(lvl + oTime);
    if (!(delay > 0.05f && delay < 30.0f) || !(next == next) || !(now == now)) return 1.0f;
    float f = 1.0f - (next - now) / delay;
    return f < 0.0f ? 0.0f : f > 1.0f ? 1.0f : f;
}

// Once per frame: is an eye at the scope (close behind the eyepiece, on its axis, looking along it)?
static void Scope_Update()
{
    static double last = 0.0;
    double now = NowSec();
    float dt = last > 0.0 ? (float)(now - last) : 0.0f;
    if (dt > 0.1f) dt = 0.1f;
    last = now;
    g_scUpdMs = GetTickCount();
    V3 E, Ob, X, Y, Z; float km = 0.0f; Pose H;
    bool can = VR_WantDual() && Scope_Sniper() && ScopeFrameT(E, Ob, X, Y, Z, km) && HeadPose(H);
    bool eng = false;
    float best = 9.0f;
    if (can) {
        float lim = g_cfg.scopeEyeDist + (g_scEng ? 0.05f : 0.0f);
        float cosLim = g_scEng ? 0.70f : 0.80f;               // within ~37 degrees of its axis (45 to stay)
        for (int s = -1; s <= 1; s += 2) {
            V3 eye = add(H.pos, mul(H.R, 0.032f * s));
            V3 d = sub(E, eye);
            float dist = len(d);
            if (dist > 0.01f && dist < lim && dot(d, X) / dist > cosLim) { eng = true; if (dist < best) best = dist; }
        }
        if (eng && dot(H.F, X) < 0.5f) eng = false;            // ...and looking along it
    }
    if (eng != g_scEng && g_scLogs < 60) {
        ++g_scLogs;
        if (eng) Log("Scope: eye at the scope (%.0f cm) - live view on", best * 100.0f);
        else Log("Scope: eye off the scope");
    }
    g_scEng = eng;
    if (!can) g_scFade = 0.0f;
    else {
        g_scFade += (eng ? dt : -dt) / 0.15f;
        if (g_scFade < 0.0f) g_scFade = 0.0f; if (g_scFade > 1.0f) g_scFade = 1.0f;
    }
    // converge on what the barrel points at - smoothed, so the edge of a wall doesn't make the view jump
    float aimLo = 40.0f * BodyUnits(), aim = g_aimDist > aimLo ? g_aimDist : aimLo;
    if (g_scConv <= 0.0f || !can) g_scConv = aim;
    else {
        float k = 1.0f - expf(-dt / 0.15f);
        g_scConv = expf(logf(g_scConv) + (logf(aim) - logf(g_scConv)) * k);
    }
}
static bool Scope_Engaged() { return g_scEng && GetTickCount() - g_scUpdMs < 500; }

static void Scope_ZoomStep(int dir)
{
    float m[4];
    int n = Scope_Mags(m);
    int z = g_scZoom + dir;
    if (z < 0) z = 0;
    if (z > n - 1) z = n - 1;
    if (z != g_scZoom) {
        g_scZoom = z;
        Pulse(1, 900);
        if (g_scLogs < 60) { ++g_scLogs; Log("Scope: zoom %.1fx", m[z]); }
    } else Pulse(1, 250);                                       // already at the end
}

bool Motion_ScopeWanted(float& tanR)
{
    if (g_scFade <= 0.0f || GetTickCount() - g_scUpdMs > 500) return false;
    static unsigned n = 0;
    ++n;
    int every = g_cfg.scopeEvery < 1 ? 1 : g_cfg.scopeEvery > 3 ? 3 : g_cfg.scopeEvery;   // (an image is good for 2 frames)
    if (every > 1 && (n % every) != 0 && Scope_HaveImage()) return false;
    float m[4];
    int nm = Scope_Mags(m);
    if (g_scZoom > nm - 1) g_scZoom = nm - 1;
    if (g_scZoom < 0) g_scZoom = 0;
    tanR = kScopeSMax * Motion_ScopeFieldTan() / m[g_scZoom];
    return true;
}

// The scope's camera (world): at its front lens, looking at the point down the barrel it converges on, rolled with
// the gun.
bool Motion_ScopeCamera(FVector& loc, FRotator& rot, float Fo[3], float Ro[3], float Uo[3])
{
    V3 E, Ob, X, Y, Z, F, R, U; float km;
    if (!g_haveEye || !ScopeFrameT(E, Ob, X, Y, Z, km) || !GunAxes(F, R, U)) return false;
    V3 Ow = ToWorldPos(Ob), Xw = ToWorldDir(X), Zw = ToWorldDir(Z), Fw = ToWorldDir(F);
    V3 muzzle;
    if (!DrawnMuzzle(1, muzzle)) muzzle = add(ToWorldPos(g_hand[1].grip.pos), mul(Fw, MuzzleFwd()));
    V3 p = add(muzzle, mul(Fw, g_scConv > 1.0f ? g_scConv : 2000.0f));   // (2000: not worked out yet)
    V3 D = norm(sub(p, Ow));
    if (dot(D, Xw) < 0.985f) D = Xw;                           // (way off: straight along the scope)
    V3 Up = norm(sub(Zw, mul(D, dot(Zw, D))));
    V3 Rt = cross(Up, D);
    loc.X = Ow.x; loc.Y = Ow.y; loc.Z = Ow.z;
    rot = RotFromAxes(D, Up);
    Fo[0] = D.x;  Fo[1] = D.y;  Fo[2] = D.z;
    Ro[0] = Rt.x; Ro[1] = Rt.y; Ro[2] = Rt.z;
    Uo[0] = Up.x; Uo[1] = Up.y; Uo[2] = Up.z;
    return true;
}

bool Motion_ScopeLens(ScopeLens& L)
{
    V3 E, Ob, X, Y, Z; float km;
    if (g_scFade <= 0.0f || !g_haveEye || !ScopeFrameT(E, Ob, X, Y, Z, km)) return false;
    V3 C = ToWorldPos(E), N = ToWorldDir(X), U = ToWorldDir(Z), R = cross(U, N);
    L.C[0] = C.x; L.C[1] = C.y; L.C[2] = C.z;
    L.N[0] = N.x; L.N[1] = N.y; L.N[2] = N.z;
    L.R[0] = R.x; L.R[1] = R.y; L.R[2] = R.z;
    L.U[0] = U.x; L.U[1] = U.y; L.U[2] = U.z;
    L.radius = kScLensR * km * g_cfg.worldScale;
    L.alpha = g_scFade;
    return true;
}

void Motion_ScopeHud(ScopeHud& h)
{
    float m[4];
    h.nZoom = Scope_Mags(m);
    h.zoom = g_scZoom < h.nZoom ? g_scZoom : h.nZoom - 1;
    h.recharge = Scope_Recharge();
}

// The engine has just freed unused objects (UObject::CollectGarbage - the whole old level when a map unloads). Every
// engine pointer held here is checked against its object table and dropped if its object went. If the player
// controller itself went, it was a level change: everything is set up afresh on the new level's first tick (even if
// the new controller lands at the old one's address, which would otherwise hide the change).
void Motion_OnObjectsFreed()
{
    auto dead = [](void* p) { return p && !UE2_IsLive(p); };
    bool levelGone = !g_lastPC || dead(g_lastPC);
    if (dead(g_viewActor)) g_viewActor = nullptr;
    if (dead(g_hudActor))  g_hudActor = nullptr;
    if (dead(g_weaponActor)) { g_weaponActor = nullptr; g_weaponSeenMs = 0; }
    if (dead(g_attachWeapon) || dead(g_attachPawn)) g_attachWeapon = g_attachPawn = nullptr;
    if (levelGone || dead(g_attachAsked)) g_attachAsked = nullptr;
    if (levelGone || dead(g_spawnPC)) g_spawnPC = nullptr;
    if (dead(g_spawnWant)) g_spawnWant = nullptr;
    if (dead(g_pkWant)) g_pkWant = nullptr;
    for (int i = 0; i < g_numWcfg; ++i) {
        WeaponCfg& w = g_wcfg[i];
        if (!levelGone && !dead(w.sm)) continue;
        w.sm = nullptr; w.verts = nullptr; w.nVerts = 0; w.vStride = 0; w.vertsTried = false; w.bboxTried = false;
        w.handleTried = false; w.muzzleTried = false;
    }
    bool holsters = levelGone, modules = levelGone, grenades = levelGone;
    for (const HSlot& sl : g_slots) if (dead(sl.weapon) || dead(sl.sm)) holsters = true;      // (def: a class's defaults)
    for (const RifleModel& m : g_rm) if (dead(m.weapon) || dead(m.sm)) modules = true;
    for (const GrenType& g : g_gt) if (dead(g.weapon) || dead(g.sm) || dead(g.projCls)) grenades = true;
    if (levelGone) { g_lastPC = nullptr; Reload_Reset(); }
    if (holsters) Holster_Reset();                     // (includes the modules)
    else if (modules) Module_Reset();
    if (grenades) Grenade_Reset();
    Scav_ObjectsFreed(levelGone);
    Turret_ObjectsFreed(levelGone);
    if (levelGone) Log("Level unloading: RCVR let go of the old level's objects");
}

// ---- the weapon spawner (the - key's page of the RCVR menu): any gun the commando can carry, anywhere.
// Given the game's own way - Pawn.GiveWeapon, what its AllWeapons cheat calls: the weapon is made straight into your
// inventory with its normal ammo (nothing is spawned in the world). A Trandoshan, Wookiee or Geonosian gun takes
// the place of the one you carry, which drops at your feet, exactly as when you pick one up (Weapon.GiveTo).
struct SpawnEntry { const char* cls; int kind; };    // CTInventory class; kind 0 gun, 1 grenade, 2 refill all ammo,
                                                     // 3 a turret (CTCharacters class: the turret spawner, end of this file)
static const SpawnEntry kSpawn[] = {
    { "DC15s", 0 }, { "DC17mBlaster", 0 }, { "DC17mSniper", 0 }, { "DC17mAntiArmor", 0 },
    { "Shotgun", 0 }, { "SMG", 0 }, { "TrandoshanRifle", 0 }, { "ConcussionRifle", 0 },
    { "Bowcaster", 0 }, { "RocketLauncher", 0 }, { "EliteBeam", 0 },
    { "ThermalDetonator", 1 }, { "SonicDetonator", 1 }, { "FlashBang", 1 }, { "EMPGrenade", 1 },
    { nullptr, 2 },
    { "EWebCannon", 3 }, { "SonicTurret", 3 }, { "GunshipCannon", 3 }, { "TrandoshanMissileTurret", 3 },
    { "WookieeCannon", 3 }, { "WookieeHeavyTurret", 3 }, { "ATTEWalkerCannon", 3 },
};
static void SpawnTurret_Tick(void* pc);                       // the turret spawner (end of this file): every game tick
static void SpawnTurret_Request(void* pc, int n);             // ...a turret asked for from the menu
static const char* SpawnTurret_Status(void* pc, const char* cls);   // ...for the menu: "on it" / "put down" / null
static const int kNumSpawn = sizeof(kSpawn) / sizeof(kSpawn[0]);
static volatile int g_spawnReq = -1;
static int   g_spawnGroup = 0;
static DWORD g_spawnUntil = 0, g_spawnNext = 0;      // ...asking again until then
int  Motion_SpawnCount() { return kNumSpawn; }
void Motion_SpawnRequest(int n) { if (n >= 0 && n < kNumSpawn) g_spawnReq = n; }

// Your body: the player controller's Pawn (not the camera's view target, which can be a turret).
static void* SpawnPawn(void* pc)
{
    static int off = -2;
    if (off == -2) { off = UE2_PropOffsetIn("Controller", "Pawn"); if (off < 0x28 || off > 0x2000) off = -1; }
    if (off < 0 || !pc || !UE2_IsLive(pc) || IsBadReadPtr((uint8_t*)pc + off, 4)) return nullptr;
    void* p = *(void**)((uint8_t*)pc + off);
    return UE2_IsLive(p) ? p : nullptr;
}
static int InvOffset()
{
    if (HOffs* o = HO()) return o->inv;
    static int off = -2;
    if (off == -2) { off = UE2_PropOffsetIn("Actor", "Inventory"); if (off < 0x28 || off > 0x2000) off = -1; }
    return off;
}
// The weapon of that class you carry, or null. Its variants count too (the elite beam you take from a Geonosian
// is an EliteBeamEnemy, multiplayer guns end in MP, the slaver's shotgun is a ShotgunSlaver) - but not its ammo.
static bool SpawnClassIs(const char* cn, const char* cls)
{
    size_t n = strlen(cls);
    return strncmp(cn, cls, n) == 0 && !strstr(cn + n, "Ammo");
}
static void* SpawnFind(void* pawn, const char* cls)
{
    int off = InvOffset();
    if (off < 0 || !pawn || IsBadReadPtr((uint8_t*)pawn + off, 4)) return nullptr;
    void* inv = *(void**)((uint8_t*)pawn + off);
    for (int n = 0; inv && n < 64; ++n) {
        if (!UE2_IsLive(inv) || IsBadReadPtr((uint8_t*)inv + off, 4)) break;
        char cn[80] = "";
        if (UE2_ClassName(inv, cn, sizeof(cn)) && SpawnClassIs(cn, cls)) return inv;
        inv = *(void**)((uint8_t*)inv + off);
    }
    return nullptr;
}
static int SpawnAmmoOff()
{
    static int off = -2;
    if (off == -2) { off = UE2_PropOffsetIn("Weapon", "AmmoType"); if (off < 0x28 || off > 0x2000) off = kOffAmmoType; }
    return off;
}
static void* SpawnAmmoOf(void* weapon)
{
    int off = SpawnAmmoOff();
    if (!weapon || IsBadReadPtr((uint8_t*)weapon + off, 4)) return nullptr;
    void* a = *(void**)((uint8_t*)weapon + off);
    return (UE2_IsLive(a) && ObjIs(a, "Ammo")) ? a : nullptr;
}
// Ammunition.AddAmmo clamps to MaxAmmo: asking for a lot fills it up.
static bool FillAmmo(void* ammo)
{
    struct { int add; int ret; uint8_t pad[32]; } p = {}; p.add = 9999;
    return ammo && UE2_CallFunction(ammo, "AddAmmo", &p);
}
static int FillAllAmmo(void* pawn)
{
    int off = InvOffset(), n = 0;
    if (off < 0 || !pawn || IsBadReadPtr((uint8_t*)pawn + off, 4)) return 0;
    void* inv = *(void**)((uint8_t*)pawn + off);
    for (int k = 0; inv && k < 64; ++k) {
        if (!UE2_IsLive(inv) || IsBadReadPtr((uint8_t*)inv + off, 4)) break;
        if (ObjIs(inv, "Ammo") && FillAmmo(inv)) ++n;
        inv = *(void**)((uint8_t*)inv + off);
    }
    return n;
}

// ---- the Wookiee rocket launcher's spare drums (RocketSpareDrums)
// The game tunes its launcher to hold just the five rockets in its drum: its tuning package (GameData\Properties\
// properties.u, whose classes' defaults it lays over its weapons' own) has RocketLauncherAmmo.MaxAmmo 5 and
// RocketLauncher.PickupAmmoCount 5 - nothing to reload it from, and another launcher you pick up only fills it back to
// five. Spare drums let it hold that many drums more: the two class defaults raised (a launcher you pick up then comes
// with them full - Weapon.GiveAmmo gives it PickupAmmoCount - and another one you pick up adds as much), and the rocket
// ammo you carry made to hold as much (Ammunition.MaxAmmo is the ammo's own: made before - at a level's start, from a
// save - it has the game's). None: the game's own, put back.
static struct {
    void* ammoCls; void* wepCls; unsigned gen;
    int offMax, offPick;
    int origMax, origPick;           // the game's own (its class defaults as found - and again whenever it puts them back)
    int wroteMax, wrotePick;         // what RCVR last left there (-1: nothing yet)
    int logged;                      // the most it holds, as last logged
    DWORD nextRun;
} g_rla = { nullptr, nullptr, 0, -2, -1, -1, -1, -1, -1, -1, 0 };
// Its classes: loaded only once something needs them - a level with a launcher in it, or the weapon spawner giving one
// (the game lays its tuning over a class's defaults as it loads it) - so looked for each time until they're there (a
// lookup by name: never loads anything).
static bool RlAmmoFind()
{
    if (g_rla.offMax == -2) {
        int o = UE2_PropOffsetIn("Ammunition", "MaxAmmo");
        g_rla.offMax = (o >= 0x28 && o < 0x1000) ? o : kOffMaxAmmo;
        int p = UE2_PropOffsetIn("Weapon", "PickupAmmoCount");
        g_rla.offPick = (p >= 0x28 && p < 0x1000) ? p : -1;
    }
    if (g_rla.gen != UE2_ObjectsGen()) { g_rla.gen = UE2_ObjectsGen(); g_rla.ammoCls = g_rla.wepCls = nullptr; }
    if (!g_rla.ammoCls) {
        void* a = UE2_LoadClass("RocketLauncherAmmo");
        void* w = a ? UE2_LoadClass("RocketLauncher") : nullptr;
        if (a && w && UE2_DefaultObject(a) && UE2_DefaultObject(w)) { g_rla.ammoCls = a; g_rla.wepCls = w; }
    }
    return g_rla.ammoCls != nullptr;
}
// The class defaults: the game's own noted, RCVR's laid over them. Returns the most the launcher should hold (0: unknown).
static int RlAmmoDefaults()
{
    void* da = UE2_DefaultObject(g_rla.ammoCls);
    void* dw = UE2_DefaultObject(g_rla.wepCls);
    if (!da || IsBadWritePtr((uint8_t*)da + g_rla.offMax, 4)) return 0;
    int* dMax = (int*)((uint8_t*)da + g_rla.offMax);
    int* dPick = (dw && g_rla.offPick > 0 && !IsBadWritePtr((uint8_t*)dw + g_rla.offPick, 4)) ? (int*)((uint8_t*)dw + g_rla.offPick) : nullptr;
    if (*dMax != g_rla.wroteMax && *dMax >= 1 && *dMax < 1000) g_rla.origMax = *dMax;
    if (dPick && *dPick != g_rla.wrotePick && *dPick >= 0 && *dPick < 1000) g_rla.origPick = *dPick;
    if (g_rla.origMax < 1) return 0;
    int drum = 5, rc = OffRC();                                  // (a drum's rockets: the launcher's clip, its ReloadCount)
    if (dw && rc > 0 && !IsBadReadPtr((uint8_t*)dw + rc, 4)) { int r = *(int*)((uint8_t*)dw + rc); if (r >= 1 && r <= 20) drum = r; }
    int spare = g_cfg.rlSpareDrums < 0 ? 0 : g_cfg.rlSpareDrums > 4 ? 4 : g_cfg.rlSpareDrums;
    int want = drum * (1 + spare);
    int mx = spare > 0 && want > g_rla.origMax ? want : g_rla.origMax;
    if (*dMax != mx) *dMax = mx;
    g_rla.wroteMax = mx;
    if (dPick && g_rla.origPick >= 0) {
        int pk = spare > 0 && want > g_rla.origPick ? want : g_rla.origPick;
        if (*dPick != pk) *dPick = pk;
        g_rla.wrotePick = pk;
    }
    if (mx != g_rla.logged) {
        g_rla.logged = mx;
        if (mx > g_rla.origMax) Log("Rocket launcher: %d spare drum%s - it holds up to %d rockets (the game's own: %d); a launcher you pick up comes with them%s",
                                    spare, spare == 1 ? "" : "s", mx, g_rla.origMax, dPick ? "" : " (its pickup count NOT found: only once you pick up another)");
        else Log("Rocket launcher: the game's own %d rockets - no spare drums", mx);
    }
    return mx;
}
// The rocket ammo you carry: made to hold `mx`. Should that come down (fewer spare drums, a save made with more), the
// rockets you have stay yours: the most it holds comes down with them as you use them.
static void RlAmmoCarried(void* pawn, int mx)
{
    int off = InvOffset();
    if (mx < 1 || off < 0 || !pawn || IsBadReadPtr((uint8_t*)pawn + off, 4)) return;
    void* inv = *(void**)((uint8_t*)pawn + off);
    for (int k = 0; inv && k < 64; ++k) {
        if (!UE2_IsLive(inv) || IsBadReadPtr((uint8_t*)inv + off, 4)) break;
        if (*(void**)((uint8_t*)inv + 0x24) == g_rla.ammoCls &&                       // (UObject::Class)
            !IsBadWritePtr((uint8_t*)inv + g_rla.offMax, 4) && !IsBadReadPtr((uint8_t*)inv + kOffAmmoAmount, 4)) {
            int* m = (int*)((uint8_t*)inv + g_rla.offMax);
            int a = *(int*)((uint8_t*)inv + kOffAmmoAmount);
            int keep = a > mx ? a : mx;
            if (*m != keep) {
                static int logs = 0;
                if ((keep > *m || keep == mx) && logs++ < 8)
                    Log("Rocket launcher: the rockets you carry - up to %d now (was %d), %d in all", keep, *m, a);
                *m = keep;
            }
        }
        inv = *(void**)((uint8_t*)inv + off);
    }
}
static void RlAmmo_Apply(void* pawn)
{
    if (!RlAmmoFind()) return;
    int mx = RlAmmoDefaults();
    if (mx > 0 && pawn) RlAmmoCarried(pawn, mx);
}
// The launcher's second lock-on salvo, whether or not RCVR keeps its drum (physical reloading off, or not reloading it
// just now): the game's FireWeapon takes each rocket twice over - each DoFire its own, then DeductAmmoAmount the clip
// count again, as far as there's any left. With the game's own five rockets there's seldom anything more to take; with
// spare drums it would take them from your reserve. What it takes beyond the salvo's rockets goes back (as
// Reload_GameTick would give it back for a drum RCVR keeps: whichever sees it first gives it back, and the other then
// finds nothing more to give). Every game tick, so the count before the salvo is the one it saw.
static void* PawnWeaponOf(void* pawn)
{
    static int off = -2;
    if (off == -2) { off = UE2_PropOffsetIn("Pawn", "Weapon"); if (off < 0x28 || off > 0x2000) off = -1; }
    if (off < 0 || !pawn || IsBadReadPtr((uint8_t*)pawn + off, 4)) return nullptr;
    void* w = *(void**)((uint8_t*)pawn + off);
    return UE2_IsLive(w) ? w : nullptr;
}
static void RlSalvoWatch(void* pc)
{
    static void* lastW = nullptr; static unsigned lastGen = 0; static int prevRC = -1, prevTotal = -1; static bool prevLock = false;
    void* w = pc && UE2_IsLive(pc) ? PawnWeaponOf(SpawnPawn(pc)) : nullptr;
    int rc = OffRC();
    if (!w || rc <= 0 || IsBadReadPtr((uint8_t*)w + rc, 4) || !RlIsLauncher(w)) { lastW = nullptr; return; }
    if (w != lastW || lastGen != UE2_ObjectsGen()) {          // (another launcher - or a new one where a freed one was)
        lastW = w; lastGen = UE2_ObjectsGen(); prevRC = prevTotal = -1; prevLock = false;
    }
    bool lock = RlSecondLock(w);
    int cur = *(int*)((uint8_t*)w + rc), total = AmmoTotal(w);
    // (also with RCVR keeping its drum: once this has given them back, the ammo's down by just the salvo's rockets and
    //  Reload_GameTick's own give-back finds nothing more to give - and should RCVR only just have taken the drum over,
    //  this tick, it hasn't seen the salvo coming: this has)
    if (prevLock && !lock && cur == 0 && prevRC > 0 && prevTotal >= 0 && total >= 0 && prevTotal - total > prevRC + 1) {
        int rest = prevTotal - (prevRC + 1);
        int give = prevRC < rest ? prevRC : rest;
        if (give > 0 && AmmoSet(w, total + give)) {
            static int logs = 0;
            if (logs++ < 6) Log("Rocket launcher: salvo of %d - the %d more the game took from your reserve given back", prevRC + 1, give);
            total += give;
        }
    }
    prevLock = lock; prevRC = cur; prevTotal = total;
}
static void RlAmmo_GameTick(void* pc)
{
    RlSalvoWatch(pc);
    DWORD now = GetTickCount();
    if ((int)(now - g_rla.nextRun) < 0) return;
    g_rla.nextRun = now + 250;
    if (!pc || !UE2_IsLive(pc)) return;
    UE2_LearnClassClass(pc);
    RlAmmo_Apply(SpawnPawn(pc));
}
static bool SpawnSwitch(void* pc, int group)
{
    struct { uint8_t f; uint8_t pad[31]; } p = {}; p.f = (uint8_t)group;
    return pc && UE2_CallFunction(pc, "SwitchWeapon", &p);
}
static void Spawn_GameTick(void* pc)
{
    g_spawnPC = pc;
    if (g_spawnWant) {                                // no holsters: keep asking until the game has switched
        DWORD now = GetTickCount();
        void* pw = PawnWeapon();
        if (pw == g_spawnWant || now >= g_spawnUntil || !UE2_IsLive(g_spawnWant)) g_spawnWant = nullptr;
        else if (now >= g_spawnNext && pw && WeaponSettled(pw) && !RefusesSwitch(pw)) { SpawnSwitch(pc, g_spawnGroup); g_spawnNext = now + 150; }
    }
    SpawnTurret_Tick(pc);
    int n = g_spawnReq;
    if (n < 0) return;
    g_spawnReq = -1;
    const SpawnEntry& e = kSpawn[n];
    if (e.kind == 3) { SpawnTurret_Request(pc, n); return; }
    void* pawn = SpawnPawn(pc);
    if (!pawn) { Log("Weapon spawner: no commando to give it to (not in a mission, or on a turret)"); Buzz(1, 500, 0.03); return; }
    if (e.kind == 2) {
        RlAmmo_Apply(pawn);                           // (room for the rocket launcher's spare drums first)
        int k = FillAllAmmo(pawn);
        Log("Weapon spawner: refilled %d kinds of ammo", k);
        Snd(g_cfg.sndGrab); Buzz(1, 3999, 0.04);
        return;
    }
    void* have = SpawnFind(pawn, e.cls);
    bool given = false;
    if (!have) {
        char path[64]; snprintf(path, sizeof(path), "CTInventory.%s", e.cls);
        bool ok = UE2_CallWithString(pawn, "GiveWeapon", path);
        have = SpawnFind(pawn, e.cls);
        given = have != nullptr;
        if (!have) {
            Log("Weapon spawner: %s - %s", e.cls, ok ? "the game didn't give it" : "Pawn.GiveWeapon not found");
            Buzz(1, 500, 0.03); BuzzLater(1, 0.08, 500, 0.03);
            return;
        }
    }
    RlAmmo_Apply(pawn);                               // (a rocket launcher: room for its spare drums)
    FillAmmo(SpawnAmmoOf(have));
    Snd(g_cfg.sndGrab); Buzz(1, 3999, 0.04);
    if (e.kind == 1) { Log("Weapon spawner: %s %s, full", e.cls, given ? "given" : "topped up"); return; }
    // into your hand: ask the game to switch to it, and with holsters take it the way a grab from a holster does
    // (they keep asking the game until it's out); without them, keep asking here for a few seconds
    int group = GroupOf(have);
    void* pw = PawnWeapon();
    bool holsters = Holster_On() && SlotOfGroup(group) >= 0;
    DWORD ms = GetTickCount();
    if (pw == have) {                                 // it's the game's weapon already: out of its holster if need be
        if (holsters && !g_rHold) { g_rHold = true; g_hsActT[1] = NowSec(); g_ret[1].weapon = nullptr; g_rWant = nullptr; }
        Log("Weapon spawner: %s - in your hand, ammo full", e.cls);
        return;
    }
    if (group <= 0) { Log("Weapon spawner: %s %s, but its weapon group is unknown - take it out with the game's keys", e.cls, given ? "given" : "carried"); return; }
    bool ok = !RefusesSwitch(pw) && SpawnSwitch(pc, group);
    if (holsters) {
        g_rHold = true; g_ret[1].weapon = nullptr; g_hsActT[1] = NowSec();
        g_rWant = have; g_rWantMs = ms;
        g_reqGroup = group; g_reqNextMs = ms + 150;
        g_ffTarget = g_cfg.fastSwap ? have : nullptr; g_ffUntil = ms + 3000;
    } else { g_spawnWant = have; g_spawnGroup = group; g_spawnUntil = ms + 4000; g_spawnNext = ms + 150; }
    Log("Weapon spawner: %s %s (group %d) - %s", e.cls, given ? "given" : "already carried", group,
        ok ? "switching to it" : "switching to it once the game lets go of the one you have");
}
// For the menu: what you have of each entry.
bool Motion_SpawnStatus(char (*out)[32], int n)
{
    for (int i = 0; i < n; ++i) out[i][0] = 0;
    void* pawn = SpawnPawn(g_spawnPC);
    if (!pawn) return false;
    void* pw = PawnWeapon();
    bool inHand = !Holster_On() || g_rHold;
    for (int i = 0; i < n && i < kNumSpawn; ++i) {
        const SpawnEntry& e = kSpawn[i];
        if (!e.cls) continue;
        if (e.kind == 3) {
            if (const char* s = SpawnTurret_Status(g_spawnPC, e.cls)) snprintf(out[i], 32, "%s", s);
            continue;
        }
        void* w = SpawnFind(pawn, e.cls);
        if (!w) continue;
        if (e.kind == 1) {
            void* a = SpawnAmmoOf(w);
            int c = (a && !IsBadReadPtr((uint8_t*)a + kOffAmmoAmount, 4)) ? *(int*)((uint8_t*)a + kOffAmmoAmount) : -1;
            if (c >= 0) snprintf(out[i], 32, "x %d", c); else snprintf(out[i], 32, "carried");
        } else snprintf(out[i], 32, "%s", w == pw && inHand ? "in hand" : "carried");
    }
    return true;
}

// ======================================================================== scavenger droids
// A scavenger droid that reaches you clamps onto your face. The game (CTGame's native attack goal) attaches it to your
// body's left hand bone - the commando's arm holding it at his face - sets PlayerController.Machine to it, and puts you
// in the PlayerPossessed state, which gives you a "weapon": the AttachedScavDroid, the first-person view of the droid on
// your visor, whose drill starts after a few seconds and kills you. The game's way off is to mash the trigger. In VR
// that first-person view was replaced by its (meshless) third-person model, so the droid simply vanished.
// Now the droid itself is drawn clamped to your face (ue2.cpp, DrawPuppet; its world copy is hidden meanwhile), digging
// at your visor (ScDig*: rearing back, slamming into the glass, grinding there - drawn pose only). Reach up
// and squeeze a grip on it and it comes off in that hand: the drill stops, your gun comes back (into its holster if
// that was your gun hand), and the droid is dazed - its AI asleep, its body following your hand. Then:
//   - stab it: a knife strike, punch or gun bash from the other hand that touches it - it blows up in your hand;
//   - shoot it: any shot that hits it - the same;
//   - throw it: let go while your hand moves fast - it flies off with your hand's speed and explodes where it lands
//     (the game's own throw-off: DamageThrown, its ragdoll, its blast);
//   - let go gently: it hangs there dazed for a moment, then comes for you again.
// While it's in your hand its blast does no damage (ExplosionDamage 0), so killing it there doesn't hurt you; a thrown
// one gets its blast back once it's 3 m from you. Engine-changing calls are made in the game tick, not mid-frame.
enum { SC_NONE, SC_FACE, SC_GRAB, SC_HELD, SC_THROWN, SC_DROP };
static const uint8_t kPhysFlying = 4, kPhysRootMotion = 12;   // EPhysics (Engine.Actor)
struct ScavState {
    int    phase;
    void*  droid;                 // the droid (TrandoshanScav)
    void*  cls;                   // ...its class (a freed droid's memory reused by another object isn't taken for it)
    void*  bot;                   // its AI controller (TrandoshanScavBot)
    int    hand;                  // the hand that has it (SC_GRAB / SC_HELD)
    V3     relO, relX, relZ;      // its centre (metres) and axes in that hand's grip frame (F, R, U parts)
    float  radius;                // its collision radius (world units)
    bool   hid;                   // its world copy was hidden by us (on your face)
    bool   cwSaved, cw;           // its bCollideWorld before your hand had it
    bool   expSaved; float exp;   // its ExplosionDamage (0 while it's in your hand)
    int    defCol;                // its class's collision (1 collide, 2 block actors, 4 block players); -1 unknown
    bool   relReq; V3 relVel;     // let go (input): thrown or dropped in the next game tick (tracking space, m/s)
    bool   stabReq; V3 stabDir;   // stabbed (input): killed in the next game tick (world direction)
    bool   nearH[2];
    double phaseT, grabT, nextBuzz, walkT;
    bool   heldLogged;
    int    drill;                 // its drill (the AttachedScavDroid "weapon"): 0 not going yet, 1 drilling, 2 the kill
    double drillT;                // ...since when it's been drilling
    V3     eye;                   // model units from its middle to the eye on its snout as it clings (kScavEye, then seen)
    V3     eyeSum; int eyeN; double eyeNext;   // ...the engine's answer, averaged over its breathing
    V3     eyeNew; bool eyeNewSet;              // ...to take at the start of the next frame (both eyes the same)
    double viewT, viewSeen;       // the game's close-up of it on your visor: first drawn, last drawn (0: not yet)
    bool   viewThud;              // ...its landing felt
};
static ScavState g_sv = {};
static bool   g_svEaten[2] = { false, false };     // that hand's squeeze went to the droid: nothing else takes it until let go
static double g_svBusyUntil[2] = { 0.0, 0.0 };     // ...or it just let go of one (the throw is not a punch)
static int    g_svLogs = 0;
static double g_svDetachT = -100.0;                 // last tear-off (outlives the droid: the drill view put away after it)

static bool Scav_Holding(int h) { return (g_sv.phase == SC_GRAB || g_sv.phase == SC_HELD) && g_sv.hand == h; }
static bool Scav_HandBusy(int h) { return Scav_Holding(h) || g_svEaten[h] || NowSec() < g_svBusyUntil[h]; }
static int  Scav_Phase() { return g_sv.phase; }
static void Scav_Reset()
{
    g_sv = ScavState(); g_sv.phase = SC_NONE; g_sv.defCol = -1;
}
static void ScColForget(bool levelGone);
static void Scav_ObjectsFreed(bool levelGone)
{
    ScColForget(levelGone);                              // (a droid waiting for its collision back)
    if (levelGone || (g_sv.droid && !UE2_IsLive(g_sv.droid))) { if (g_sv.phase != SC_NONE) Log("Scav droid: forgotten (%s)", levelGone ? "level unloading" : "it's gone"); Scav_Reset(); }
    else if (g_sv.bot && !UE2_IsLive(g_sv.bot)) g_sv.bot = nullptr;
}

// ---- engine offsets (by name), learnt once the engine's Class class is known
struct ScavOffs { int machine, pawnCtrl, enemy, target, base, physics, health, vel, radius, weapon, pending, inv;
                  int cwOff, hidOff, delOff, colOff[3]; uint32_t cwMask, hidMask, delMask, colMask[3]; };
static ScavOffs* ScO()
{
    static ScavOffs o = {}; static int state = 0; static int tries = 0; static DWORD next = 0;
    if (state == 1) return &o;
    if (state == 2 || GetTickCount() < next) return nullptr;
    next = GetTickCount() + 2000;
    uint32_t m = 0; int off = -1;
    if (!UE2_BoolProp("Actor", "bCollideWorld", off, m)) {                    // (the Class class isn't known yet)
        if (++tries >= 15) { state = 2; Log("Scav droid: bool properties can't be read - droids on your face are left to the game"); }
        return nullptr;
    }
    o.cwOff = off; o.cwMask = m;
    auto look = [](const char* c, const char* n) { int v = UE2_PropOffsetIn(c, n); return (v >= 0x28 && v < 0x2000) ? v : -1; };
    o.machine = look("Controller", "Machine"); o.pawnCtrl = look("Pawn", "Controller");
    o.enemy = look("Controller", "Enemy"); o.target = look("Controller", "Target");
    o.base = look("Actor", "Base"); o.physics = look("Actor", "Physics"); o.vel = look("Actor", "Velocity");
    o.health = look("Pawn", "Health"); o.radius = look("Actor", "CollisionRadius");
    o.weapon = look("Pawn", "Weapon"); o.pending = look("Pawn", "PendingWeapon"); o.inv = look("Actor", "Inventory");
    bool b = UE2_BoolProp("Actor", "bHidden", o.hidOff, o.hidMask) && UE2_BoolProp("Actor", "bDeleteMe", o.delOff, o.delMask);
    static const char* const cn[3] = { "bCollideActors", "bBlockActors", "bBlockPlayers" };
    for (int i = 0; i < 3; ++i) b = UE2_BoolProp("Actor", cn[i], o.colOff[i], o.colMask[i]) && b;
    bool ok = b && o.machine > 0 && o.pawnCtrl > 0 && o.enemy > 0 && o.base > 0 && o.physics > 0 && o.vel > 0 && o.health > 0 &&
              o.radius > 0 && o.weapon > 0;
    state = ok ? 1 : 2;
    Log(ok ? "Scav droid: Controller.Machine +0x%X, Pawn.Controller +0x%X, Controller.Enemy +0x%X, Actor.Physics +0x%X - droids on your face can be grabbed"
           : "Scav droid: engine fields not found (Machine +0x%X, Pawn.Controller +0x%X, Enemy +0x%X, Physics +0x%X) - droids on your face are left to the game",
        o.machine, o.pawnCtrl, o.enemy, o.physics);
    return ok ? &o : nullptr;
}
static bool ScBit(void* a, int off, uint32_t mask) { return off > 0 && !IsBadReadPtr((uint8_t*)a + off, 4) && (*(uint32_t*)((uint8_t*)a + off) & mask) != 0; }
static void ScSetBit(void* a, int off, uint32_t mask, bool on)
{
    if (off <= 0 || IsBadReadPtr((uint8_t*)a + off, 4)) return;
    uint32_t* d = (uint32_t*)((uint8_t*)a + off);
    *d = on ? (*d | mask) : (*d & ~mask);
}
static void* ScPtr(void* a, int off) { return (a && off > 0 && !IsBadReadPtr((uint8_t*)a + off, 4)) ? *(void**)((uint8_t*)a + off) : nullptr; }
static FVector ScLoc(void* a)
{
    int lo, ro; FVector v = { 0, 0, 0 };
    if (a && UE2_ActorOffsets(lo, ro) && !IsBadReadPtr((uint8_t*)a + lo, 12)) v = *(FVector*)((uint8_t*)a + lo);
    return v;
}
// Its class's name has `sub` in it. Kept per class (classes stay put), not per object: a destroyed actor's memory can be
// reused by another object before any garbage collection.
static bool ScClassHas(void* obj, const char* sub)
{
    if (!obj || !UE2_IsLive(obj) || IsBadReadPtr((uint8_t*)obj + 0x24, 4)) return false;
    void* cls = *(void**)((uint8_t*)obj + 0x24);
    static void* kc[16]; static const char* ks[16]; static bool kr[16]; static int kn = 0; static unsigned gen = 0;
    if (gen != UE2_ObjectsGen()) { gen = UE2_ObjectsGen(); kn = 0; }
    for (int i = 0; i < kn; ++i) if (kc[i] == cls && ks[i] == sub) return kr[i];
    char c[96] = "";
    bool r = UE2_ClassName(obj, c, sizeof(c)) && strstr(c, sub) != nullptr;
    int slot = kn < 16 ? kn++ : (int)(((uintptr_t)cls >> 4) & 15);
    kc[slot] = cls; ks[slot] = sub; kr[slot] = r;
    return r;
}
// The droid we have, still at its address (not freed and something else put there).
static bool ScSame(void* d) { return d && d == g_sv.droid && g_sv.cls && UE2_IsLive(d) && *(void**)((uint8_t*)d + 0x24) == g_sv.cls; }
// A droid that's still there: in the engine, not destroyed, not dead.
static bool ScAlive(void* d)
{
    ScavOffs* o = ScO();
    if (!o || !d || !UE2_IsLive(d) || !ScClassHas(d, "Scav")) return false;
    if (d == g_sv.droid && g_sv.cls && *(void**)((uint8_t*)d + 0x24) != g_sv.cls) return false;
    if (ScBit(d, o->delOff, o->delMask)) return false;
    return FAt(d, o->health) > 0.0f;
}
static bool ScavOn()
{
    return g_cfg.scavGrab && g_cfg.motionControls && Motion_Active() && !VR_InScreenMode() && !g_calib;
}
static float* ScExp(void* d)                            // TrandoshanScav.ExplosionDamage (null: not found)
{
    static int off = -2;
    if (off == -2) { off = UE2_PropOffsetOf(d, "ExplosionDamage"); if (off < 0x28 || off > 0x2000) off = -1; }
    return (off > 0 && d && !IsBadReadPtr((uint8_t*)d + off, 4)) ? (float*)((uint8_t*)d + off) : nullptr;
}

// ---- on your face it digs at your visor: it rears back, slams its head into the glass and grinds there with a drill's
// twist and chatter, shifting its grip between blows - quicker and harder the longer it's on you, frantic once its drill
// starts the kill, and it rounds on a hand that reaches for it. Only the drawn copy moves (its world copy is hidden,
// hanging on your body). Each blow thuds in both controllers and the drill bites the glass (the game's own sounds).
struct ScDigState {
    double t0, t;                 // its start, the last update (s)
    double phase;                 // through this blow: 0 rears back, .45 strikes, .55 grinds, 1 next blow
    int    blow;                  // blows so far
    float  from[4], to[4];        // where it settles for this blow and the last: right, up (m), roll, yaw (rad)
    float  in, dr, du;            // this frame's drawn pose: towards your eyes, right, up (m) from where it clings
    float  pitch, yaw, roll;      // ...nose up, turn, twist (rad)
    float  grind;                 // 0..1 pressed into the glass, drilling
    float  hand;                  // -1..1 (smoothed): a hand reaching for it, on its left / right
    float  e;                     // 0..1 (smoothed): how far its attack has got
    bool   frenzy;                // its drill is making the kill
    double nextVox, nextBite;
};
static ScDigState g_dig = {};
static const char* const kScavBite = "GEN_Sound.Weapons.wep_GEN_scavDrill_Glass_st";   // its drill biting glass
static float ScHash(uint32_t x) { x ^= x >> 16; x *= 0x7feb352dU; x ^= x >> 15; x *= 0x846ca68bU; x ^= x >> 16; return (float)(x & 0xFFFFFF) / 16777215.0f; }
static float ScSmooth(float x) { x = x < 0.0f ? 0.0f : x > 1.0f ? 1.0f : x; return x * x * (3.0f - 2.0f * x); }
static float ScOsc(double t, double hz, double ph) { return (float)sin(6.283185307179586 * hz * t + ph); }
static void ScDigNewBlow()
{
    for (int i = 0; i < 4; ++i) g_dig.from[i] = g_dig.to[i];
    uint32_t s = (uint32_t)g_dig.blow * 2654435761U + 0x9E37U;
    g_dig.to[0] = (ScHash(s + 1) - 0.5f) * 0.026f;     // ±1.3 cm left / right
    g_dig.to[1] = (ScHash(s + 2) - 0.5f) * 0.018f;     // ±0.9 cm up / down
    g_dig.to[2] = (ScHash(s + 3) - 0.5f) * 0.36f;      // ±10° twist
    g_dig.to[3] = (ScHash(s + 4) - 0.5f) * 0.24f;      // ±7° turn
}
static void ScDigStart()
{
    g_dig = ScDigState();
    g_dig.t0 = g_dig.t = NowSec();
    g_dig.phase = 0.5;                                  // it lands with a blow
    g_dig.nextVox = g_dig.t + 0.5;
    g_dig.blow = (int)(GetTickCount() & 0xFFFF); ScDigNewBlow(); ScDigNewBlow();
}
static void ScScreech(bool scream)
{
    static const char* const vox[8] = {
        "GEN_Sound.Droids.drd_GEN_scavengerVox_01", "GEN_Sound.Droids.drd_GEN_scavengerVox_02", "GEN_Sound.Droids.drd_GEN_scavengerVox_03",
        "GEN_Sound.Droids.drd_GEN_scavengerVox_04", "GEN_Sound.Droids.drd_GEN_scavengerVox_05", "GEN_Sound.Droids.drd_GEN_scavengerVox_06",
        "GEN_Sound.Droids.drd_GEN_scavengerVox_07", "GEN_Sound.Droids.drd_GEN_scavengerVox_08" };
    static const char* const scr[3] = {
        "GEN_Sound.Droids.drd_GEN_scavengerScrm_01", "GEN_Sound.Droids.drd_GEN_scavengerScrm_02", "GEN_Sound.Droids.drd_GEN_scavengerScrm_03" };
    uint32_t r = (uint32_t)(GetTickCount() * 2654435761U) >> 7;
    Snd(scream ? scr[r % 3] : vox[r % 8]);
}
// Once a frame while it's on your face. True: a blow landed this frame.
static float ScFaceReach(V3 P, const V3& C, const V3& E);
static bool ScDigUpdate(const V3& C, const V3& E, const V3& R)
{
    double now = NowSec();
    float dt = (float)(now - g_dig.t); g_dig.t = now;
    if (!(dt > 0.0f)) dt = 0.0f;
    if (dt > 0.05f) dt = 0.05f;                          // (a hitch, the menu: no leap)
    double t = now - g_dig.t0;
    float target = ScSmooth(((float)t - 0.3f) / 6.0f);  // it gets going over six seconds...
    if (g_sv.drill >= 1) {                               // ...or with its drill (six seconds to the kill, in the game)
        float k = 0.35f + 0.65f * ScSmooth((float)(now - g_sv.drillT) / 6.0f);
        if (target < k) target = k;
    }
    g_dig.frenzy = g_sv.drill >= 2;
    if (g_dig.frenzy) target = 1.0f;
    g_dig.e += (target - g_dig.e) * fminf(1.0f, dt * 2.0f);
    float e = g_dig.e;
    // a free hand reaching for it: it turns on that hand and thrashes
    float side = 0.0f, nearest = 0.35f;
    for (int h = 0; h < 2; ++h) {
        const Hand& hd = g_hand[h];
        if (!hd.grip.valid) continue;
        float L = ScFaceReach(hd.grip.pos, C, E);
        if (L >= nearest) continue;
        nearest = L;
        V3 d = sub(hd.grip.pos, E);
        float s = dot(d, R) / fmaxf(len(d), 0.05f);
        side = (s < -1.0f ? -1.0f : s > 1.0f ? 1.0f : s) * (1.0f - L / 0.35f);
    }
    g_dig.hand += (side - g_dig.hand) * fminf(1.0f, dt * 6.0f);
    float agit = 1.0f + 0.8f * fminf(1.0f, fabsf(g_dig.hand) * 1.5f);
    // the blow: rear back, strike, grind
    float period = (1.25f - 0.6f * e) * (g_dig.frenzy ? 0.62f : 1.0f);
    double ph0 = g_dig.phase;
    g_dig.phase += dt / period;
    bool struck = ph0 < 0.55 && g_dig.phase >= 0.55;
    if (g_dig.phase >= 1.0) { g_dig.phase -= 1.0; ++g_dig.blow; ScDigNewBlow(); }
    float p = (float)g_dig.phase;
    float back = 0.024f + 0.012f * e, close = 0.008f + 0.006f * e;          // metres away from / into your face
    float rear = 0.28f + 0.14f * e, dip = 0.07f + 0.05f * e;               // nose up as it rears, down into the glass
    float in, du, pitch, grind;
    if (p < 0.45f) { float s = ScSmooth(p / 0.45f); in = -back * s; pitch = rear * s; du = 0.010f * s; grind = 0.0f; }
    else if (p < 0.55f) { float k = (p - 0.45f) / 0.10f; k *= k; in = -back + (back + close) * k; pitch = rear - (rear + dip) * k; du = 0.010f * (1.0f - k); grind = 0.0f; }
    else { float k = ScSmooth((p - 0.55f) / 0.45f); in = close * (1.0f - k); pitch = -dip * (1.0f - k); du = 0.0f; grind = 1.0f - k; }
    if (g_dig.frenzy && grind < 0.7f) grind = 0.7f;
    float m = p < 0.45f ? ScSmooth(p / 0.45f) : 1.0f;                     // shifts its grip while it rears back
    float sR = g_dig.from[0] + (g_dig.to[0] - g_dig.from[0]) * m, sU = g_dig.from[1] + (g_dig.to[1] - g_dig.from[1]) * m;
    float sRoll = g_dig.from[2] + (g_dig.to[2] - g_dig.from[2]) * m, sYaw = g_dig.from[3] + (g_dig.to[3] - g_dig.from[3]) * m;
    // chatter: the drill shaking it, hardest while it grinds
    float c = (0.0006f + 0.0012f * e) * (1.0f + 1.2f * grind) * agit;       // metres
    float ca = (0.008f + 0.014f * e) * (1.0f + 1.2f * grind) * agit;        // radians
    g_dig.in = in + c * (ScOsc(t, 23.0, 0.0) + 0.6f * ScOsc(t, 31.7, 1.3));
    g_dig.dr = sR + 0.5f * c * ScOsc(t, 19.3, 0.7) + 0.006f * ScOsc(t, 0.31, 0.0);
    g_dig.du = du + sU + 0.5f * c * ScOsc(t, 27.1, 2.1) + 0.005f * ScOsc(t, 0.23, 1.0);
    g_dig.pitch = pitch + 0.6f * ca * ScOsc(t, 17.7, 1.9);
    g_dig.yaw = sYaw + 0.5f * ca * ScOsc(t, 13.1, 0.4) - 0.35f * g_dig.hand;
    g_dig.roll = sRoll + ca * ScOsc(t, 21.0, 0.4) + grind * (0.10f + 0.06f * e) * ScOsc(t, 9.0, 0.0);   // screwing itself in
    g_dig.grind = grind;
    return struck;
}
// ---- where it is
// As it clings (its HeadAttachBreathe pose - the game's pose for a droid clamped onto a head) its head hangs curled down
// in front of its body. On your face that head - the eye on its snout - is put just in front of your eyes, with its body
// above and ahead of it. Model units from its middle to that eye (mesh data, X forward, Y right, Z up); the engine's own
// answer (its eye bone, read as it's drawn) replaces it once seen. Its snout reaches kScavSnout further towards you.
static const V3    kScavEye = { 18.6f, 14.8f, -26.5f };
static const float kScavSnout = 16.0f;
static float ScDS()                                     // its DrawScale (as ue2.cpp reads it when it measures its eye)
{
    int o = UE2_DrawScaleOffset();
    float ds = (o >= 0x28 && o < 0x1000 && g_sv.droid) ? FAt(g_sv.droid, o) : 0.0f;
    return (ds > 0.01f && ds < 20.0f) ? ds : 1.0f;
}
// Its pose on your face (tracking space), moved by the digging: its middle O (where the actor goes), its axes X (nose)
// and Z (up), and its head E (the eye on its snout).
static void ScFaceFrame(const Pose& H, float in, float dr, float du, float pitch, float yaw, float roll, V3& O, V3& X, V3& Z, V3& E)
{
    float k = ScDS() / g_cfg.worldScale;                                     // metres per model unit
    float dist = fmaxf(g_cfg.scavFaceDist, (UE2_NearClip() + 0.5f) / g_cfg.worldScale) + kScavSnout * k - in;   // its snout
                                                                             // scavFaceDist from your eyes
    float nearM = (UE2_NearClip() + 0.5f) / g_cfg.worldScale;               // (never into your eyes, nor so near that the
    float minD = fmaxf(0.5f * g_cfg.scavFaceDist, nearM) + kScavSnout * k;   //  game cuts its snout away)
    if (dist < minD) dist = minD;
    E = add(add(add(H.pos, mul(H.F, dist)), mul(H.R, dr)), mul(H.U, du - 0.02f));
    float cy = cosf(yaw), sy = sinf(yaw), cp = cosf(pitch), sp = sinf(pitch);
    V3 Fy = add(mul(H.F, cy), mul(H.R, sy));
    X = norm(add(mul(Fy, -cp), mul(H.U, sp)));                               // its nose: at you, raised by the pitch
    Z = add(mul(H.U, cp), mul(Fy, sp));
    Z = norm(RotAxis(Z, X, roll));
    V3 Y = cross(Z, X);
    V3 e = (g_sv.eye.x != 0.0f || g_sv.eye.z != 0.0f) ? g_sv.eye : kScavEye;
    O = sub(E, mul(add(add(mul(X, e.x), mul(Y, e.y)), mul(Z, e.z)), k));     // turned about its head
}
// ...this frame (the digging, if it's on)
static bool ScFaceNow(V3& O, V3& X, V3& Z, V3& E);
// Drawing it on your face (ue2.cpp): where its eye bone is as drawn, in model units from its middle - the engine's own
// answer for where its head is as it clings, averaged over its breathing (and kept for the next droid).
static V3   g_svEyeSeen = { 0, 0, 0 };
static bool g_svEyeKnown = false;
bool Motion_ScavWantsEye() { return g_sv.phase == SC_FACE && g_sv.eyeN < 30 && NowSec() >= g_sv.eyeNext; }
void Motion_ScavEyeSeen(float x, float y, float z)
{
    double now = NowSec();
    static int bad = 0;
    if (!(fabsf(x) < 120.0f && fabsf(y) < 120.0f && fabsf(z) < 120.0f) || x * x + y * y + z * z < 25.0f) {
        g_sv.eyeNext = now + 0.5;
        if (bad++ < 3) Log("Scav droid: its eye bone answered %.1f %.1f %.1f model units from its middle - not used", x, y, z);
        return;
    }
    g_sv.eyeSum = add(g_sv.eyeSum, v3(x, y, z)); ++g_sv.eyeN; g_sv.eyeNext = now + 0.11;
    V3 avg = mul(g_sv.eyeSum, 1.0f / (float)g_sv.eyeN);
    V3 from = g_svEyeKnown ? g_svEyeSeen : kScavEye;
    float w = g_sv.eyeN >= 4 ? 1.0f : (float)g_sv.eyeN / 4.0f;              // (in over the first half second: no jump)
    g_sv.eyeNew = add(mul(from, 1.0f - w), mul(avg, w)); g_sv.eyeNewSet = true;
    if (g_sv.eyeN == 30) {
        static int logs = 0;
        if (logs++ < 3) Log("Scav droid: its eye is %.1f %.1f %.1f model units from its middle as it clings (seen as it's drawn; the mesh data said %.1f %.1f %.1f)",
                            avg.x, avg.y, avg.z, kScavEye.x, kScavEye.y, kScavEye.z);
        g_svEyeSeen = avg; g_svEyeKnown = true;
    }
}
// On your face (tracking space): its middle and axes, and its head.
static bool ScFacePoseT(V3& C, V3& X, V3& Z, V3* head = nullptr)
{
    V3 E;
    if (!ScFaceNow(C, X, Z, E)) return false;
    if (head) *head = E;
    return true;
}
// ...in the world (placed as your hands are)
static bool ScFacePoseW(FVector& loc, FRotator& rot)
{
    V3 C, X, Z;
    if (!ScFacePoseT(C, X, Z)) return false;
    V3 Cw = ToWorldPos(C);
    if (!(fabsf(Cw.x) < 1e7f && fabsf(Cw.y) < 1e7f && fabsf(Cw.z) < 1e7f)) return false;   // (false for NaN too)
    loc.X = Cw.x; loc.Y = Cw.y; loc.Z = Cw.z;
    rot = RotFromAxes(ToWorldDir(X), ToWorldDir(Z));
    return true;
}
// How far a hand (tracking space) is from the droid on your face: from the line from its head to its middle.
static float ScFaceReach(V3 P, const V3& C, const V3& E)
{
    V3 ab = sub(C, E); float L2 = dot(ab, ab);
    float t = L2 > 1e-8f ? dot(sub(P, E), ab) / L2 : 0.0f;
    t = t < 0.0f ? 0.0f : t > 1.0f ? 1.0f : t;
    return len(sub(P, add(E, mul(ab, t))));
}
static bool ScFaceNow(V3& O, V3& X, V3& Z, V3& E)
{
    Pose H;
    if (!HeadPose(H)) return false;
    bool dig = g_cfg.scavDig && g_dig.t0 > 0.0;
    if (dig) ScFaceFrame(H, g_dig.in, g_dig.dr, g_dig.du, g_dig.pitch, g_dig.yaw, g_dig.roll, O, X, Z, E);
    else ScFaceFrame(H, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, O, X, Z, E);
    return true;
}
// In the hand that has it (tracking space / world)
static bool ScHeldPoseT(V3& C, V3& X, V3& Z)
{
    const Hand& hd = g_hand[g_sv.hand & 1];
    if (!hd.grip.valid) return false;
    V3 F = hd.grip.F, R = hd.grip.R, U = hd.grip.U;
    C = add(hd.grip.pos, add(add(mul(F, g_sv.relO.x), mul(R, g_sv.relO.y)), mul(U, g_sv.relO.z)));
    X = add(add(mul(F, g_sv.relX.x), mul(R, g_sv.relX.y)), mul(U, g_sv.relX.z));
    Z = add(add(mul(F, g_sv.relZ.x), mul(R, g_sv.relZ.y)), mul(U, g_sv.relZ.z));
    return len(X) > 0.5f && len(Z) > 0.5f;
}
static bool ScHeldPoseW(FVector& loc, FRotator& rot)
{
    V3 C, X, Z;
    if (!ScHeldPoseT(C, X, Z)) return false;
    V3 Cw = ToWorldPos(C);
    if (!(fabsf(Cw.x) < 1e7f && fabsf(Cw.y) < 1e7f && fabsf(Cw.z) < 1e7f)) return false;   // (false for NaN too)
    loc.X = Cw.x; loc.Y = Cw.y; loc.Z = Cw.z;
    rot = RotFromAxes(ToWorldDir(norm(X)), ToWorldDir(norm(Z)));
    return true;
}

// ---- the game's own close-up of it on your visor: the AttachedScavDroid "weapon" (mesh HudArmsScav) - the droid clamped
// over the visor, arms hooked over the top of the helmet, claws on its edges, its drill bit spinning at the glass - with
// the game's own animation (it lands, drills, and makes the final push). The game composes it in front of its camera:
// in its model units the drill bit is 22.8 ahead and 3.3 down as it drills, its body 48 ahead and 13 up. In VR your
// eyes are that camera - locked to your headset - and it's shrunk so its drill bit is ScavVisorDistance from your eyes:
// the game's picture at the size of your helmet. (The commando's arm and knife in it are left out: ue2.cpp.)
static const float kViewDrillX = 22.8f, kViewDrillZ = -3.3f, kViewBodyX = 47.8f, kViewBodyZ = 12.9f;
static const float kViewNearX = 15.2f;                          // its nearest part (claw tips) as it drills
// Metres from your eyes to its drill bit: ScavVisorDistance, but never so near that its claws are inside the game's
// near clipping plane (nothing nearer than that is drawn - at 8 cm its drill bit and claws were simply cut away).
static float ScViewDist()
{
    float minD = (UE2_NearClip() + 0.6f) * kViewDrillX / (kViewNearX * g_cfg.worldScale);
    return g_cfg.scavVisorDist > minD ? g_cfg.scavVisorDist : minD;
}
static float ScViewK() { return ScViewDist() * g_cfg.worldScale / kViewDrillX; }   // its DrawScale
static bool  ScDrillViewUp() { return g_cfg.scavDrillView && g_sv.viewT > 0.0 && NowSec() - g_sv.viewSeen < 0.3; }
static V3    g_viewShake = { 0, 0, 0 };                         // its drill rattling it on your visor (metres: forward, right,
static float g_viewRoll = 0.0f;                                 // up; radians) - once per frame, from Scav_Input
static bool ScDrillViewPose(FVector& loc, FRotator& rot, float& scale)
{
    Pose H;
    if (!HeadPose(H)) return false;
    V3 P = add(H.pos, add(add(mul(H.F, g_viewShake.x), mul(H.R, g_viewShake.y)), mul(H.U, g_viewShake.z)));
    V3 U = norm(RotAxis(H.U, H.F, g_viewRoll));
    V3 Pw = ToWorldPos(P);
    if (!(fabsf(Pw.x) < 1e7f && fabsf(Pw.y) < 1e7f && fabsf(Pw.z) < 1e7f)) return false;   // (false for NaN too)
    loc.X = Pw.x; loc.Y = Pw.y; loc.Z = Pw.z;
    rot = RotFromAxes(ToWorldDir(H.F), ToWorldDir(U));
    scale = ScViewK();
    return scale > 0.01f && scale < 5.0f;
}
// Its drill bit and its body (tracking space): what a hand reaches for.
static void ScViewPoints(const Pose& H, V3& D, V3& B)
{
    float m = ScViewK() / g_cfg.worldScale;                        // metres per model unit
    D = add(H.pos, add(mul(H.F, kViewDrillX * m), mul(H.U, kViewDrillZ * m)));
    B = add(H.pos, add(mul(H.F, kViewBodyX * m), mul(H.U, kViewBodyZ * m)));
}
// Once a frame while it's up: it rattles on your visor with its drill, harder as it gets going, violently at the kill;
// the controllers thud as it lands and rumble with its drill.
static void ScViewFeel(double now)
{
    double t = now - g_sv.viewT;
    float e = g_dig.e;
    float a = g_dig.frenzy ? 0.0025f : 0.0004f + 0.0009f * e;     // metres
    float r = g_dig.frenzy ? 0.025f : 0.004f + 0.008f * e;       // radians
    g_viewShake = v3(0.6f * a * (ScOsc(t, 23.0, 0.0) + 0.6f * ScOsc(t, 31.7, 1.3)), 0.5f * a * ScOsc(t, 19.3, 0.7), 0.5f * a * ScOsc(t, 27.1, 2.1));
    g_viewRoll = r * ScOsc(t, 21.0, 0.4);
    if (!g_sv.viewThud && t >= 0.65) {                           // (the game's landing: its drill hits the glass 0.7 s in)
        g_sv.viewThud = true;
        Buzz(0, 3999, 0.09); Buzz(1, 3999, 0.09); g_sv.nextBuzz = now + 0.1;
    }
    if (now < g_sv.nextBuzz) return;
    float lvl = g_dig.frenzy ? 3000.0f + 999.0f * (0.5f + 0.5f * ScOsc(t, 7.0, 0.0))
              : g_sv.drill >= 1 ? (650.0f + 1100.0f * e) * (0.8f + 0.2f * ScOsc(t, 6.0, 0.0))
              : 300.0f;
    unsigned short us = (unsigned short)fminf(3999.0f, lvl);
    Buzz(0, us, 0.06); Buzz(1, us, 0.06); g_sv.nextBuzz = now + 0.05;
}

// ---- the canvas hook (ue2.cpp), for each first-person overlay the game draws. 1: it's the game's first-person view of
// the droid on your visor (arms and droid - they'd float in VR): draw the droid itself instead. 2: another overlay (your
// gun, still on its way down as the droid lands): draw it, and the droid too. 0: nothing to do with a droid.
int Motion_ScavOverlay(void* overlayActor, const char* cls, void** droid, FVector& loc, FRotator& rot, float& fov, float& scale)
{
    *droid = nullptr; scale = 0.0f;
    if (!overlayActor || !cls || overlayActor == g_hudActor || !ScavOn() || !ScO()) return 0;
    bool drillView = strstr(cls, "AttachedScavDroid") != nullptr;
    void* d = g_sv.droid;
    bool face = d && (g_sv.phase == SC_FACE || g_sv.phase == SC_GRAB) && ScAlive(d);   // (not one that died this frame)
    if (!drillView && !face) return 0;
    float gfv = VR_GameFov();
    if (drillView && face && g_sv.phase == SC_FACE && g_cfg.scavDrillView && ScDrillViewPose(loc, rot, scale)) {
        double now = NowSec();                                   // the game's own close-up, drilling at your visor
        if (g_sv.viewT <= 0.0) {
            g_sv.viewT = now;
            if (g_svLogs++ < 60) Log("Scav droid: the game's close-up of it is up - drawn on your visor (DrawScale %.3f, drill bit %.0f cm from your eyes%s)",
                                     scale, ScViewDist() * 100.0f, ScViewDist() > g_cfg.scavVisorDist + 0.001f ? ", further than ScavVisorDistance: its claws kept beyond the near clipping plane" : "");
        }
        g_sv.viewSeen = now;
        if (gfv > 1.0f) fov = gfv;
        return 3;
    }
    if (face && g_sv.phase == SC_FACE && ScDrillViewUp()) face = false;   // (the close-up shows it - not the whole droid too)
    if (!drillView && !face) return 0;
    static uint64_t drawnF = ~0ull; static int drawnEye = -1;   // once per eye: the first overlay of the frame draws it
    bool again = drawnF == VR_FrameIndex() && drawnEye == VR_CurrentEye();
    if (face && !again) { drawnF = VR_FrameIndex(); drawnEye = VR_CurrentEye(); }
    if (again) face = false;
    if (!drillView && !face) return 0;
    float fv = fov;
    if (gfv > 1.0f) fv = gfv;                                    // real camera FOV = true size
    bool ok = false;
    if (face) {
        if (g_sv.phase == SC_FACE) ok = ScFacePoseW(loc, rot);
        else ok = ScHeldPoseW(loc, rot) || ScFacePoseW(loc, rot);   // (tearing it off: in your hand already)
    }
    if (ok) *droid = d;                                          // (in your hand after that: drawn where it really is)
    if (drillView) { fov = fv; return 1; }
    if (!ok) return 0;
    fov = fv;
    return 2;
}

// ---- input (once per frame, first of everything that uses a grip)
static void Scav_Input(float)
{
    Edge* grip[2] = { &eLGrip, &eRGrip };
    for (int h = 0; h < 2; ++h) if (!grip[h]->down) g_svEaten[h] = false;
    if (Menu_IsOpen() || g_calib || VR_InScreenMode() || !ScavOn()) return;   // (the game tick lets go of it if need be)
    double now = NowSec();
    if (g_sv.phase == SC_FACE) {
        if (g_sv.eyeNewSet) { g_sv.eye = g_sv.eyeNew; g_sv.eyeNewSet = false; }   // (where its head is, as seen drawing it)
        bool viewUp = ScDrillViewUp();                          // the game's close-up of it is on your visor
        Pose H;
        bool haveH = HeadPose(H);
        if (g_dig.t0 <= 0.0) ScDigStart();
        bool struck = false;                                     // (how far its attack has got - and the whole droid's
        {                                                        // digging, if that's what's drawn)
            V3 C0, X0, Z0, E0;
            if (haveH && ScFaceNow(C0, X0, Z0, E0)) struck = ScDigUpdate(C0, E0, H.R);
        }
        if (viewUp) ScViewFeel(now);                             // (its sounds are the game's own, from its animation)
        else if (g_cfg.scavDig) {                                // it digs at your visor
            if (struck) {                                        // a blow: a thud, and its drill bites the glass
                Buzz(0, 3999, 0.06); Buzz(1, 3999, 0.06); g_sv.nextBuzz = now + 0.07;
                Snd(kScavBite);
                if (g_svLogs < 60 && g_dig.blow % 8 == 1) { ++g_svLogs; Log("Scav droid: digging at your visor (attack %.0f%%%s)", g_dig.e * 100.0f, g_dig.frenzy ? ", its drill making the kill" : ""); }
            }
            if (g_dig.frenzy && now >= g_dig.nextBite) { Snd(kScavBite); g_dig.nextBite = now + 0.28; }
            if (now >= g_dig.nextVox) {                          // and it shrieks at you now and then
                ScScreech(g_dig.e > 0.85f);
                g_dig.nextVox = now + 2.4 + 2.0 * ScHash((uint32_t)g_dig.blow * 7919U);
            }
            if (now >= g_sv.nextBuzz) {                          // the drill: harder while it grinds
                unsigned short us = (unsigned short)fminf(3999.0f, 450.0f + 500.0f * g_dig.e + g_dig.grind * (1300.0f + 900.0f * g_dig.e));
                Buzz(0, us, 0.06); Buzz(1, us, 0.06); g_sv.nextBuzz = now + 0.05;
            }
        } else if (now >= g_sv.nextBuzz) { Buzz(0, 700, 0.03); Buzz(1, 700, 0.03); g_sv.nextBuzz = now + 0.12; }   // the drill
        V3 C, X, Z, E;
        if (!ScFacePoseT(C, X, Z, &E)) return;                   // (where the whole droid is on your face this frame)
        V3 vD = C, vB = C;
        if (viewUp && haveH) ScViewPoints(H, vD, vB);
        for (int h = 0; h < 2; ++h) {
            const Hand& hd = g_hand[h];
            bool free = h == 0 ? (!Reload_HoldsCell() && !Module_Busy() && !Grenade_Busy(0))
                               : (g_cfg.holsters && !Grenade_Busy(1));       // the gun hand: its gun can go in its holster
            float dist = !hd.grip.valid ? 1e9f : (viewUp && haveH) ? ScFaceReach(hd.grip.pos, vB, vD)   // (its drill or body
                                                                    : ScFaceReach(hd.grip.pos, C, E);   //  / its head or body)
            bool nearNow = free && dist < g_cfg.scavGrabRadius;
            if (nearNow && !g_sv.nearH[h]) { Buzz(h, 2200, 0.03); g_sv.nextBuzz = now + 0.04; }   // (felt over the drill)
            g_sv.nearH[h] = nearNow;
            if (!nearNow || !grip[h]->pressed || g_svEaten[h]) continue;
            grip[h]->pressed = false; g_svEaten[h] = true;
            // it stays just as it was on your face, now held by that hand (the close-up: the whole droid comes off with its
            // head in your hand)
            V3 P = hd.grip.pos, hF = hd.grip.F, hR = hd.grip.R, hU = hd.grip.U;
            V3 o = (viewUp && haveH) ? sub(C, E) : sub(C, P);
            float L = len(o);
            if (L > 0.7f) o = mul(o, 0.7f / L);
            g_sv.relO = v3(dot(o, hF), dot(o, hR), dot(o, hU));
            g_sv.relX = v3(dot(X, hF), dot(X, hR), dot(X, hU));
            g_sv.relZ = v3(dot(Z, hF), dot(Z, hR), dot(Z, hU));
            g_sv.hand = h; g_sv.phase = SC_GRAB; g_sv.grabT = now; g_sv.relReq = g_sv.stabReq = false;
            if (h == 0 && g_lHold) g_lHold = false;                    // (a second pistol in that hand: back in its holster)
            Snd(g_cfg.sndGrab); Buzz(h, 3999, 0.07);
            if (g_cfg.scavDig) ScScreech(true);                       // it shrieks as it's torn off
            if (g_svLogs++ < 60) Log("Scav droid: grabbed with your %s hand (%.2f m from it, %.2f m from its middle) - tearing it off", h ? "gun" : "free", dist, L);
            return;
        }
        return;
    }
    if (g_sv.phase == SC_GRAB || g_sv.phase == SC_HELD) {
        int h = g_sv.hand & 1;
        if (g_sv.phase == SC_HELD && now >= g_sv.nextBuzz) {     // it struggles in your hand
            Buzz(h, 1500, 0.02); g_sv.nextBuzz = now + 0.16 + 0.12 * (double)((GetTickCount() >> 4) & 3) / 3.0;
        }
        if (g_sv.relReq || g_sv.stabReq) return;
        bool toggle = g_cfg.gripMode == 1;
        bool letGo = toggle ? (grip[h]->pressed && !g_svEaten[h]) : !grip[h]->down;
        if (!letGo) return;
        if (toggle) { grip[h]->pressed = false; g_svEaten[h] = true; }
        grip[h]->released = false;
        g_svBusyUntil[h] = now + 0.6;
        if (g_sv.phase == SC_GRAB) {                             // let go before it came off: it's still on your face
            g_sv.phase = SC_FACE;
            if (g_svLogs++ < 60) Log("Scav droid: let go before it came off - still on your face");
            return;
        }
        g_sv.relReq = true; g_sv.relVel = ThrowVelT(h);
        return;
    }
}
// A strike from your other hand (knife, fist, gun bash) that touched the droid in your hand. Points: world.
static bool Scav_Struck(int hand, const V3* pts, int np, V3 dir)
{
    if (g_sv.phase != SC_HELD || hand == g_sv.hand || g_sv.stabReq || g_sv.relReq) return false;
    FVector c; FRotator r;
    if (!ScHeldPoseW(c, r)) return false;
    float reach = (g_sv.radius > 1.0f ? g_sv.radius : 20.0f) * 0.85f + 6.0f;
    for (int i = 0; i < np; ++i) {
        float dx = pts[i].x - c.X, dy = pts[i].y - c.Y, dz = pts[i].z - c.Z;
        if (dx * dx + dy * dy + dz * dz > reach * reach) continue;
        g_sv.stabReq = true; g_sv.stabDir = dir;
        if (g_svLogs++ < 60) Log("Scav droid: your %s hand struck the droid in your other hand", hand ? "gun" : "free");
        return true;
    }
    return false;
}

// ---- game tick
static void ScUnhide()
{
    ScavOffs* o = ScO();
    if (o && g_sv.hid && ScSame(g_sv.droid)) ScSetBit(g_sv.droid, o->hidOff, o->hidMask, false);
    g_sv.hid = false;
}
static void ScForget() { Scav_Reset(); }
static void ScRestoreWorld(void* d);
static void ScRestoreBlast(void* d);
// Whatever was changed on the droid we had is put back (if it's still there), before it's forgotten.
static void ScRelinquish()
{
    void* d = g_sv.droid;
    ScUnhide();
    if (g_sv.phase == SC_HELD && ScAlive(d)) { ScRestoreWorld(d); ScRestoreBlast(d); }   // (a thrown one keeps its blast
    ScForget();                                                                          // off: it may still be by you)
}
static void ScEnterFace(void* d)
{
    ScavOffs* o = ScO();
    Scav_Reset();
    g_sv.droid = d; g_sv.cls = *(void**)((uint8_t*)d + 0x24); g_sv.phase = SC_FACE; g_sv.phaseT = NowSec();
    g_dig.t0 = 0.0;                                              // (it starts digging on the next frame)
    g_viewShake = v3(0, 0, 0); g_viewRoll = 0.0f;
    g_sv.bot = ScPtr(d, o->pawnCtrl);
    if (g_sv.bot && !UE2_IsLive(g_sv.bot)) g_sv.bot = nullptr;
    float r = FAt(d, o->radius);
    g_sv.radius = r < 10.0f ? 10.0f : r > 40.0f ? 40.0f : r;
    int dso = UE2_DrawScaleOffset();
    float ds = (dso >= 0x28 && dso < 0x1000) ? FAt(d, dso) : 0.0f;
    g_sv.eye = g_svEyeKnown ? g_svEyeSeen : kScavEye;
    ScSetBit(d, o->hidOff, o->hidMask, true); g_sv.hid = true;  // drawn on your visor instead (the game never hides it: a save
                                                                 // made with it on your face has it hidden - shown again after)
    if (g_svLogs++ < 60) {
        char cn[64] = "?", bn[64] = "?"; UE2_ClassName(d, cn, sizeof(cn)); if (g_sv.bot) UE2_ClassName(g_sv.bot, bn, sizeof(bn));
        uint8_t ph = IsBadReadPtr((uint8_t*)d + o->physics, 1) ? 255 : *((uint8_t*)d + o->physics);
        Log("Scav droid: a %s is on your face (radius %.0f, DrawScale %.2f, health %.0f, physics %d, "
            "collision %d%d%d, controller %s) - squeeze a grip on it to tear it off", cn, r, ds, FAt(d, o->health), ph,
            (int)ScBit(d, o->colOff[0], o->colMask[0]), (int)ScBit(d, o->colOff[1], o->colMask[1]), (int)ScBit(d, o->colOff[2], o->colMask[2]), bn);
    }
}
static void ScLeaveFace(const char* why)
{
    ScUnhide();
    if (g_svLogs++ < 60) Log("Scav droid: off your face (%s)", why);
    ScForget();
}
// The drill "weapon": its drill going (it hurts you each tick once drilling, and its timer starts the kill) / stopped.
static int      g_offDrilling = -2;
static uint32_t g_maskDrilling = 0;
static bool ScDrilling(void* w)
{
    if (g_offDrilling == -2 && !UE2_BoolProp("AttachedScavDroid", "StartedDrilling", g_offDrilling, g_maskDrilling)) g_offDrilling = -1;
    return g_offDrilling > 0 && ScBit(w, g_offDrilling, g_maskDrilling);
}
static void ScStopDrill(void* w)
{
    if (g_offDrilling == -2 && !UE2_BoolProp("AttachedScavDroid", "StartedDrilling", g_offDrilling, g_maskDrilling)) g_offDrilling = -1;
    if (g_offDrilling > 0) ScSetBit(w, g_offDrilling, g_maskDrilling, false);
    struct { float r; int loop; uint8_t pad[16]; } st = {};
    UE2_CallNative(w, "SetTimer", &st);                          // (rate 0: its timer - the kill - cleared)
}
static void* ScPawnWeapon(void* pawn)
{
    ScavOffs* o = ScO();
    void* w = o ? ScPtr(pawn, o->weapon) : nullptr;
    return (w && UE2_IsLive(w)) ? w : nullptr;
}
static bool ScCall(void* obj, const char* fn) { uint8_t p[64] = {}; return UE2_CallFunction(obj, fn, p); }
static void ScSetPhysics(void* a, uint8_t ph) { struct { uint8_t p; uint8_t pad[31]; } s = {}; s.p = ph; UE2_CallNative(a, "SetPhysics", &s); }
static uint8_t ScPhysics(void* a) { ScavOffs* o = ScO(); return (o && !IsBadReadPtr((uint8_t*)a + o->physics, 1)) ? *((uint8_t*)a + o->physics) : 255; }
// Its AI goes to sleep (as the game does to a stunned turret: a sleep reflex, no enemy, no target).
static void ScDaze(void* d)
{
    ScavOffs* o = ScO();
    void* bot = ScPtr(d, o->pawnCtrl);
    if (bot && !UE2_IsLive(bot)) bot = nullptr;
    g_sv.bot = bot;
    bool slept = false;
    if (bot) {
        struct { float t; uint8_t pad[32]; } sl = {}; sl.t = 600.0f;
        slept = UE2_CallFunction(bot, "AddReflexSleepGoal", &sl);
        struct { void* e; uint8_t pad[32]; } se = {};
        UE2_CallFunction(bot, "SetEnemy", &se);
        ScCall(bot, "StopFiring");
        if (o->enemy > 0) *(void**)((uint8_t*)bot + o->enemy) = nullptr;
        if (o->target > 0) *(void**)((uint8_t*)bot + o->target) = nullptr;
    }
    if (g_svLogs++ < 60) Log("Scav droid: dazed (%s)", !bot ? "it has no controller" : slept ? "its AI asleep" : "AddReflexSleepGoal NOT found");
}
static void ScHold(void* pawn);
// Torn off: your gun back at once. The drill view's put-away is the game's own throw-off animation (1.7 s of the
// commando's arm prising the droid off - with the droid already in your hand): ended at once (AnimEnd, as the
// holsters' fast swap does); with FastSwap the gun's draw after it too - so you can shoot or stab straight away.
static void*  g_svSwapFrom = nullptr;               // the drill view going down
static void*  g_svSwapTo = nullptr;                 // the gun coming back (null: whichever the game brings up)
static double g_svSwapUntil = 0.0;
static bool   g_svSwapDown = false;                 // ...its put-away ended (once: the game takes it from there)
static void ScFastSwap(void* pawn)
{
    if (!g_svSwapFrom) return;
    if (!pawn || NowSec() > g_svSwapUntil) { g_svSwapFrom = g_svSwapTo = nullptr; return; }
    void* pw = ScPawnWeapon(pawn);
    const char* st = pw ? UE2_StateName(pw) : nullptr;
    if (!st) return;
    struct { int ch; uint8_t pad[32]; } p = {};
    static int logs = 0;
    if (pw == g_svSwapFrom) {
        if (!g_svSwapDown && _stricmp(st, "DownWeapon") == 0) {
            g_svSwapDown = true;
            bool ok = UE2_CallFunction(pw, "AnimEnd", &p);
            if (logs++ < 10) Log("Scav droid: the drill view put away at once (%s)", ok ? "its throw-off animation skipped" : "AnimEnd NOT found");
        }
        return;
    }
    if (_stricmp(st, "Active") == 0 && g_cfg.fastSwap && (pw == g_svSwapTo || !g_svSwapTo)) {
        bool ok = UE2_CallFunction(pw, "AnimEnd", &p);
        if (logs++ < 10) Log("Scav droid: your gun is back at once (%s)", ok ? "its draw animation skipped" : "AnimEnd NOT found");
        if (!ok) g_svSwapFrom = g_svSwapTo = nullptr;
        return;
    }
    g_svSwapFrom = g_svSwapTo = nullptr;                // out and ready (or something else is going on: left to the game)
}
// Off your face, into your hand: the start of the game's own throw-off (PlayerPossessed.ThrowScav: off your body,
// Machine = None, back to walking), then the drill put away and your gun back, without killing it.
static void ScDetach(void* pc, void* pawn)
{
    ScavOffs* o = ScO();
    void* d = g_sv.droid;
    double now = NowSec();
    void* w = ScPawnWeapon(pawn);
    bool drill = w && ScClassHas(w, "AttachedScavDroid");
    if (!drill && now - g_sv.grabT < 1.0) return;                // the game is still bringing its drill view up: in a moment
    if (drill) ScStopDrill(w);
    struct { void* base; FVector floor; uint8_t pad[32]; } sb = {}; sb.floor.Z = 1.0f;
    bool okBase = UE2_CallNative(d, "SetBase", &sb);
    *(void**)((uint8_t*)pc + o->machine) = nullptr;
    struct { int st; int label; uint8_t pad[32]; } gs = {}; gs.st = UE2_MakeName("PlayerWalking");
    bool okState = UE2_CallNative(pc, "GotoState", &gs);         // (its EndState: your body falls/walks again, the
                                                                 // helmet's droid display off)
    if (const char* st = UE2_StateName(pc)) if (_stricmp(st, "PlayerPossessed") == 0) {   // didn't take: the game's own way
        ScCall(pc, "ThrowScav");                                 // (Machine is None now: it only goes back to walking)
        if (g_svLogs++ < 60) Log("Scav droid: GotoState didn't change the state - ThrowScav instead ('%s')", UE2_StateName(pc) ? UE2_StateName(pc) : "?");
    }
    bool okSwitch = drill && ScCall(pawn, "SwitchToLastWeapon");
    if (okSwitch) {                                              // (and that switch done at once: ScFastSwap)
        void* to = o->pending > 0 ? ScPtr(pawn, o->pending) : nullptr;
        g_svSwapFrom = w; g_svSwapTo = (to && UE2_IsLive(to)) ? to : nullptr; g_svSwapUntil = now + 3.0; g_svSwapDown = false;
    }
    ScDaze(d);
    if (ScPhysics(d) != kPhysRootMotion) ScSetPhysics(d, kPhysRootMotion);   // held: the latch's own physics (it stays where
                                       // it's put; PHYS_None would look for a floor to stand on, and a pawn based off that falls)
    g_sv.cw = ScBit(d, o->cwOff, o->cwMask); g_sv.cwSaved = true;
    ScSetBit(d, o->cwOff, o->cwMask, false);                     // in your hand it goes wherever your hand does
    ScUnhide();
    if (float* e = ScExp(d)) { g_sv.exp = *e; g_sv.expSaved = true; *e = 0.0f; }
    {   // its class's collision, to give it back if it comes round
        void* cls = ScPtr(d, 0x24); void* def = cls ? UE2_DefaultObject(cls) : nullptr;
        g_sv.defCol = -1;
        if (def && !IsBadReadPtr(def, 0x100)) {
            g_sv.defCol = 0;
            for (int i = 0; i < 3; ++i) if (ScBit(def, o->colOff[i], o->colMask[i])) g_sv.defCol |= 1 << i;
        }
    }
    if (g_sv.hand == 1 && g_cfg.holsters) { g_rHold = false; g_rWant = nullptr; g_reqGroup = 0; g_twoHanded = false; }   // the gun
                                                                 // hand has the droid: its gun is in the holster
    g_sv.phase = SC_HELD; g_sv.phaseT = g_svDetachT = g_sv.walkT = now; g_sv.heldLogged = false;
    ScHold(pawn);                                                // (into your hand now, not shown at your face for a frame)
    if (g_svLogs++ < 60)
        Log("Scav droid: torn off - SetBase %s (base now %s), state %s ('%s'), drill weapon %s, blast %s while it's in your hand",
            okBase ? "ok" : "NOT found", ScPtr(d, o->base) ? "STILL SET" : "none", okState ? "changed" : "GotoState NOT found",
            UE2_StateName(pc) ? UE2_StateName(pc) : "?", !drill ? "not out" : okSwitch ? "put away" : "SwitchToLastWeapon NOT found",
            g_sv.expSaved ? "off" : "unknown (ExplosionDamage not found)");
}
// In your hand: it goes where your hand does (moved properly: SetLocation / SetRotation), with your hand's speed.
static void ScHold(void* pawn)
{
    ScavOffs* o = ScO();
    void* d = g_sv.droid;
    FVector loc; FRotator rot;
    if (!ScHeldPoseW(loc, rot)) return;                          // (hand not tracked: it stays where it is)
    if (ScPtr(d, o->base)) { struct { void* base; FVector floor; uint8_t pad[32]; } sb = {}; sb.floor.Z = 1.0f; UE2_CallNative(d, "SetBase", &sb); }
    if (ScPhysics(d) != kPhysRootMotion) ScSetPhysics(d, kPhysRootMotion);
    struct { FVector v; int noCheck; int ret; uint8_t pad[32]; } pl = {}; pl.v = loc;   // SetLocation(NewLocation, optional bNoCheck)
    struct { FRotator r; int ret; uint8_t pad[32]; } pr = {}; pr.r = rot;
    bool moved = UE2_CallFunction(d, "SetLocation", &pl) && pl.ret;
    UE2_CallFunction(d, "SetRotation", &pr);
    V3 v = HandVelWorld(g_sv.hand & 1);
    FVector* pv = (FVector*)((uint8_t*)d + o->vel); pv->X = v.x; pv->Y = v.y; pv->Z = v.z;
    if (void* bot = g_sv.bot) if (UE2_IsLive(bot)) {             // no enemy, no target (its death would dive at you)
        if (o->enemy > 0) *(void**)((uint8_t*)bot + o->enemy) = nullptr;
        if (o->target > 0) *(void**)((uint8_t*)bot + o->target) = nullptr;
    }
    if (g_sv.expSaved) if (float* e = ScExp(d)) *e = 0.0f;
    if (!g_sv.heldLogged && g_svLogs < 60) {
        g_sv.heldLogged = true; ++g_svLogs;
        FVector at = ScLoc(d);
        Log("Scav droid: in your hand (%s, %.0f units from where it was put)", moved ? "SetLocation ok" : "SetLocation REFUSED",
            sqrtf((at.X - loc.X) * (at.X - loc.X) + (at.Y - loc.Y) * (at.Y - loc.Y) + (at.Z - loc.Z) * (at.Z - loc.Z)));
    }
    (void)pawn;
}
static void ScRestoreWorld(void* d)
{
    ScavOffs* o = ScO();
    if (g_sv.cwSaved) { ScSetBit(d, o->cwOff, o->cwMask, g_sv.cw); g_sv.cwSaved = false; }
}
static void ScRestoreBlast(void* d)
{
    if (g_sv.expSaved) if (float* e = ScExp(d)) *e = g_sv.exp;
    g_sv.expSaved = false;
}
// Let go fast: the game's own throw-off - you're the thrower (it doesn't go off on you), your hand's speed, DamageThrown:
// its ragdoll flies and it explodes where it hits something. False: it couldn't be thrown (it's still in your hand).
static bool ScThrow(void* pawn)
{
    ScavOffs* o = ScO();
    void* d = g_sv.droid;
    float ws = g_cfg.worldScale;
    V3 vw = mul(ToWorldDir(g_sv.relVel), ws * g_cfg.scavThrowScale);
    float sp = len(vw);
    if (!(sp < 1e30f)) { vw = v3(0, 0, 0); sp = 0.0f; }
    if (sp > 3000.0f) { vw = mul(vw, 3000.0f / sp); sp = 3000.0f; }
    static void* thrownCls = nullptr;
    if (!thrownCls || !UE2_IsLive(thrownCls)) thrownCls = UE2_LoadClass("Engine.DamageThrown");
    if (!thrownCls) {
        if (g_svLogs++ < 60) Log("Scav droid: DamageThrown not found - let go of it instead");
        return false;
    }
    void* bot = g_sv.bot && UE2_IsLive(g_sv.bot) ? g_sv.bot : nullptr;
    if (bot && o->enemy > 0) *(void**)((uint8_t*)bot + o->enemy) = pawn;    // its Thrower: you
    ScRestoreWorld(d);
    FVector* pv = (FVector*)((uint8_t*)d + o->vel); pv->X = vw.x; pv->Y = vw.y; pv->Z = vw.z;
    if (sp > 1.0f) { struct { FRotator r; int ret; uint8_t pad[32]; } pr = {}; pr.r = RotFromAxes(mul(vw, 1.0f / sp), v3(0, 0, 1)); UE2_CallFunction(d, "SetRotation", &pr); }
    struct { float dmg; void* inst; FVector loc; FVector mom; void* type; int bone; float ret; uint8_t pad[32]; } t = {};
    t.dmg = 1000.0f; t.inst = pawn; t.loc = ScLoc(d); t.type = thrownCls;
    UE2_CallFunction(d, "TakeDamage", &t);
    Snd(g_cfg.sndGrenThrow); Buzz(g_sv.hand & 1, 3000, 0.05);
    if (ScAlive(d)) {                                            // it didn't take it: it's let go of instead
        if (bot && o->enemy > 0 && UE2_IsLive(bot)) *(void**)((uint8_t*)bot + o->enemy) = nullptr;
        if (g_svLogs++ < 60) Log("Scav droid: thrown at %.1f m/s, but DamageThrown didn't kill it - let go of instead", sp / ws);
        return false;
    }
    g_sv.phase = SC_THROWN; g_sv.phaseT = NowSec();             // (its blast comes back once it's clear of you)
    if (g_svLogs++ < 60) Log("Scav droid: thrown at %.1f m/s", sp / ws);
    return true;
}
// Let go gently: it hangs there, dazed, and comes round in a moment.
static void ScDrop()
{
    void* d = g_sv.droid;
    ScavOffs* o = ScO();
    ScRestoreWorld(d);
    ScRestoreBlast(d);
    V3 vw = mul(ToWorldDir(g_sv.relVel), g_cfg.worldScale);
    if (!(len(vw) < 1e30f)) vw = v3(0, 0, 0);
    FVector* pv = (FVector*)((uint8_t*)d + o->vel); pv->X = vw.x; pv->Y = vw.y; pv->Z = vw.z;
    ScSetPhysics(d, kPhysFlying);
    g_sv.phase = SC_DROP; g_sv.phaseT = NowSec();
    if (g_svLogs++ < 60) Log("Scav droid: let go - it hangs there dazed for a moment");
}
// Not overlapping you (its blocking can come back without the two of you stuck in each other).
static bool ScApart(void* d, void* pawn)
{
    ScavOffs* o = ScO();
    if (!pawn || !o) return true;
    FVector a = ScLoc(d), b = ScLoc(pawn);
    float rr = FAt(d, o->radius) + FAt(pawn, o->radius) + 4.0f;
    return (a.X - b.X) * (a.X - b.X) + (a.Y - b.Y) * (a.Y - b.Y) > rr * rr;
}
// Its class's collision back (the latch left it colliding but blocking nothing) - once it's off you, so the two of you
// aren't stuck in each other: retried each game tick until it is (or it's gone, back on a face, or 20 s pass).
static struct { void* d; void* cls; int col; double until; } g_svCol = {};
static void ScSetCol(void* d, int col)
{
    struct { int a, b, c; uint8_t pad[16]; } sc = {};
    sc.a = (col & 1) ? 1 : 0; sc.b = (col & 2) ? 1 : 0; sc.c = (col & 4) ? 1 : 0;
    UE2_CallNative(d, "SetCollision", &sc);
}
static void ScColRetry(void* pawn)
{
    void* d = g_svCol.d;
    if (!d) return;
    bool gone = !UE2_IsLive(d) || *(void**)((uint8_t*)d + 0x24) != g_svCol.cls || !ScAlive(d) || NowSec() > g_svCol.until ||
                (d == g_sv.droid && g_sv.phase != SC_NONE);
    if (gone) { g_svCol.d = nullptr; return; }
    if (!ScApart(d, pawn)) return;
    ScSetCol(d, g_svCol.col);
    g_svCol.d = nullptr;
    if (g_svLogs++ < 60) Log("Scav droid: off you now - its collision is back");
}
static void ScColForget(bool levelGone) { if (levelGone || (g_svCol.d && !UE2_IsLive(g_svCol.d))) g_svCol.d = nullptr; }
static void ScWake(void* pawn)
{
    void* d = g_sv.droid;
    if (ScPhysics(d) != kPhysFlying) ScSetPhysics(d, kPhysFlying);
    if (g_sv.defCol > 0) {                                       // its blocking back only once it's off you
        if (ScApart(d, pawn)) { ScSetCol(d, g_sv.defCol); if (g_svCol.d == d) g_svCol.d = nullptr; }
        else { g_svCol.d = d; g_svCol.cls = g_sv.cls; g_svCol.col = g_sv.defCol; g_svCol.until = NowSec() + 20.0; }
    }
    void* bot = g_sv.bot && UE2_IsLive(g_sv.bot) ? g_sv.bot : nullptr;
    bool woke = bot && ScCall(bot, "ThrowScav");                 // (CTBot.ThrowScav clears its reflexes - the sleep)
    if (bot && pawn) { struct { void* e; uint8_t pad[32]; } se = {}; se.e = pawn; UE2_CallFunction(bot, "SetEnemy", &se); }
    if (g_svLogs++ < 60) Log("Scav droid: came round (%s)", woke ? "awake" : "its AI couldn't be woken - it stays dazed");
    ScForget();
}
// Stabbed in your hand: it dies there (its blast is off while you hold it).
static void ScStab(void* pawn)
{
    ScavOffs* o = ScO(); MeleeOffs* m = MOffs();
    void* d = g_sv.droid;
    g_sv.stabReq = false;
    void* type = nullptr;
    void* w = ScPawnWeapon(pawn);
    if (w && m && m->dmgType > 0) type = ScPtr(w, m->dmgType);
    if (type && !UE2_IsLive(type)) type = nullptr;
    if (!type) type = UE2_LoadClass("Engine.DamageType");
    struct { float dmg; void* inst; FVector loc; FVector mom; void* type; int bone; float ret; uint8_t pad[32]; } t = {};
    t.dmg = 1000.0f; t.inst = pawn; t.loc = ScLoc(d); t.type = type;
    t.mom.X = g_sv.stabDir.x * 20000.0f; t.mom.Y = g_sv.stabDir.y * 20000.0f; t.mom.Z = g_sv.stabDir.z * 20000.0f;
    float h0 = FAt(d, o->health);
    UE2_CallFunction(d, "TakeDamage", &t);
    bool dead = !ScAlive(d);
    if (g_svLogs++ < 60) Log("Scav droid: stabbed in your hand - health %.0f -> %s", h0, dead ? "dead" : "still alive");
    if (dead) { Buzz(g_sv.hand & 1, 3999, 0.1); ScForget(); }
}
// With nothing on your face, the drill "weapon" must not be out (its drill would kill you): after a tear-off it's put away,
// and one left in your inventory (a tear-off before it came up) is taken out of it.
static void ScDrillAway(void* pawn)
{
    ScavOffs* o = ScO();
    void* w = ScPawnWeapon(pawn);
    if (w && ScClassHas(w, "AttachedScavDroid")) {
        const char* st = UE2_StateName(w);
        if (st && _stricmp(st, "DownWeapon") == 0) return;      // (on its way out: it deletes itself)
        ScStopDrill(w);
        static DWORD next = 0;
        if (GetTickCount() < next) return;
        next = GetTickCount() + 300;
        bool ok = ScCall(pawn, "SwitchToLastWeapon");
        if (g_svLogs++ < 60) Log("Scav droid: its drill view was out with nothing on your face ('%s') - put away (%s)", st ? st : "?",
                                 ok ? "ok" : "SwitchToLastWeapon NOT found");
        return;
    }
    static DWORD nextScan = 0;
    if (o->inv <= 0 || o->pending <= 0 || GetTickCount() < nextScan) return;   // (one still coming up is left alone)
    nextScan = GetTickCount() + 500;
    void* pend = ScPtr(pawn, o->pending);
    void* inv = ScPtr(pawn, o->inv);
    for (int n = 0; inv && n < 64; ++n) {
        if (!UE2_IsLive(inv)) break;
        void* nx = ScPtr(inv, o->inv);
        if (inv != w && inv != pend && ScClassHas(inv, "AttachedScavDroid")) {
            ScStopDrill(inv);
            struct { void* item; uint8_t pad[32]; } di = {}; di.item = inv;
            bool ok = UE2_CallFunction(pawn, "DeleteInventory", &di);
            bool gone = ok && UE2_Destroy(inv);
            if (g_svLogs++ < 60) Log("Scav droid: a drill view left in your inventory - %s", !ok ? "DeleteInventory NOT found" : gone ? "removed" : "taken out (not destroyed)");
            break;
        }
        inv = nx;
    }
}
static void Scav_GameTick(void* pc)
{
    if (!pc || (g_sv.phase == SC_NONE && !g_cfg.scavGrab && !g_svCol.d && !g_svSwapFrom)) return;   // (a droid's collision
                                                                                                        // still to give back)
    UE2_LearnClassClass(pc);
    ScavOffs* o = ScO();
    if (!o || IsBadReadPtr((uint8_t*)pc + o->machine, 4)) return;
    void* pawn = SpawnPawn(pc);
    double now = NowSec();
    bool on = ScavOn();
    void* m = *(void**)((uint8_t*)pc + o->machine);
    const char* st = UE2_StateName(pc);
    bool possessed = st && _stricmp(st, "PlayerPossessed") == 0;
    bool onFace = possessed && m && ScAlive(m);
    bool ours = g_sv.droid && m == g_sv.droid && (g_sv.phase == SC_FACE || g_sv.phase == SC_GRAB);
    if (onFace && on && pawn && !ours) {                         // a droid on your face that isn't ours yet (or is back on it)
        void* old = g_sv.droid;
        if (old && old != m && ScAlive(old) && (g_sv.phase == SC_HELD || g_sv.phase == SC_DROP)) {   // another one: the one in
            if (g_sv.phase == SC_HELD) ScDrop();                                                     // your hand comes round
            ScWake(pawn);
        } else ScRelinquish();
        ScEnterFace(m);
    }
    if (pawn) { ScColRetry(pawn); ScFastSwap(pawn); }
    switch (g_sv.phase) {
    case SC_FACE:
    case SC_GRAB:
        if (!onFace || m != g_sv.droid) { ScLeaveFace(!possessed ? "the game's own throw-off, or you went down" : "it died"); break; }
        if (!on) { ScLeaveFace("droid grabbing off / VR paused"); break; }
        if (g_sv.hid && !ScBit(m, o->hidOff, o->hidMask)) ScSetBit(m, o->hidOff, o->hidMask, true);
        if (pawn) {                                              // how far its drill has got (it digs harder)
            void* w = ScPawnWeapon(pawn);
            int lvl = 0;
            if (w && ScClassHas(w, "AttachedScavDroid")) {
                const char* ws = UE2_StateName(w);
                if (ws && _stricmp(ws, "Drilling") == 0) lvl = 2;
                else if (ScDrilling(w)) lvl = 1;
            }
            if (lvl > g_sv.drill) {
                if (g_sv.drill == 0) g_sv.drillT = now;
                g_sv.drill = lvl;
                if (g_svLogs++ < 60) Log("Scav droid: its drill %s", lvl == 2 ? "is making the kill (2 s)" : "has started");
            }
        }
        if (g_sv.phase == SC_GRAB && pawn) ScDetach(pc, pawn);
        break;
    case SC_HELD:
        if (!ScAlive(g_sv.droid)) {
            if (g_svLogs++ < 60) Log("Scav droid: destroyed in your hand (shot, or blown up)");
            ScForget(); break;
        }
        if (!g_cfg.scavGrab || !g_cfg.motionControls || !pawn) { ScDrop(); break; }
        if (st && StrHasI(st, "walking")) g_sv.walkT = now;
        else if (now - g_sv.walkT > 0.5) { ScDrop(); break; }  // you went down, took a turret...
        if (!on) break;                                          // paused, or your hand isn't tracked: it stays where it is
        if (g_sv.stabReq) { ScStab(pawn); break; }
        if (g_sv.relReq) {
            g_sv.relReq = false;
            float sp = len(g_sv.relVel);
            if (sp >= g_cfg.scavThrowSpeed) ScThrow(pawn);
            if (g_sv.phase == SC_HELD) ScDrop();                 // (slow - or the throw couldn't be made)
            break;
        }
        ScHold(pawn);
        break;
    case SC_THROWN: {
        void* d = g_sv.droid;
        if (!ScSame(d) || ScBit(d, o->delOff, o->delMask)) { ScForget(); break; }   // it went off
        int lo, ro; float dist2 = 0.0f;
        if (pawn && UE2_ActorOffsets(lo, ro)) {
            FVector a = *(FVector*)((uint8_t*)d + lo), b = *(FVector*)((uint8_t*)pawn + lo);
            dist2 = (a.X - b.X) * (a.X - b.X) + (a.Y - b.Y) * (a.Y - b.Y) + (a.Z - b.Z) * (a.Z - b.Z);
        }
        float farU = 3.0f * g_cfg.worldScale;
        if (dist2 > farU * farU) { ScRestoreBlast(d); if (g_svLogs++ < 60) Log("Scav droid: clear of you - its blast is back"); ScForget(); }
        else if (now - g_sv.phaseT > 8.0) ScForget();            // (still near you: its blast stays off)
        break; }
    case SC_DROP:
        if (!ScAlive(g_sv.droid)) { ScForget(); break; }
        if (now - g_sv.phaseT > 1.5 && (ScApart(g_sv.droid, pawn) || now - g_sv.phaseT > 6.0)) ScWake(pawn);
        break;
    default: break;
    }
    if (!possessed && !m && pawn && g_cfg.scavGrab) ScDrillAway(pawn);   // (after the game's own throw-off too: it's
                                                                         // on its way out by then, and left alone)
}

// ======================================================================================================================
// ---- Turrets: the guns you can man (Engine.Turret - the E-Web cannon, the Trandoshan missile turret, the Wookiee cannons
// (one runs along a rail), the Wookiee heavy turret, the Geonosian sonic cannon, the crashed gunship's beam cannon, the
// AT-TE's cannon). On one, the game's controller is in its PlayerManningTurret state: each tick it turns the gun by the
// mouse (Turret.ChangeAngle: at most the gun's Speed a second, within its limits), looks along the gun (its Camera bone)
// and fires through a first-person "weapon" drawn in front of its camera, arms and all; the gun itself is hidden.
// In VR: you stay where you were when you got on (your seat, fixed on the turret - it doesn't swing you round with the
// gun). The gun itself is shown (un-hidden, as the game's own behind view has it), and you take hold of it with either
// grip, anywhere on it: the points you took follow your hands, the gun turning about its own two pivots to bring them
// there (through ChangeAngle, so its speed and limits are the game's), and your gloves stay where they took hold. Either
// trigger fires (the left one while that hand holds the gun); each shot kicks in the hands on it and plays the gun's own
// recoil. The game's first-person arms and gun aren't drawn - its first-person gun is moved so that its muzzles are the
// real gun's, so shots and flashes leave the real barrels. While you hold it, the right stick turns you round the turret,
// and the gun with you. The left stick runs a rail-mounted gun along its rail.
struct TuHand { bool hold; V3 g; V3 od; V3 rP, rX, rY, rZ; double farT, lostT; int handle; };   // od: the controller's
                                                    // pointing in the gun's frame; handle: the glove on the gunner's left
                                                    // (0) or right (1) handle, -1 where it took hold
static struct TuState {
    void*    t;                 // the turret you're manning (Controller.Machine), null when none
    char     cls[48];
    DWORD    tickMs;            // the last game tick on it
    int      ticks;             // game ticks since you got on
    bool     seated;            // your seat (your room's origin on the turret) is taken
    V3       seatB, pivB;       // ...and the yaw pivot, in the turret's own frame (units)
    unsigned recenter;          // the recentres as of the seat (a recentre takes the seat afresh)
    float    orbit, orbitMin, orbitMax;   // radians turned round it with the stick since the seat, and how far it may go
    bool     unlimited;         // turns all the way round (the stick may take you all the way round it)
    bool     noYawLimit;        // ...its bUnlimitedYaw: no yaw limits to keep it within
    int      speed;             // its Speed (units a second)
    bool     reface;            // (recentred: face along the gun again)
    bool     sit;               // its gunner sits (SitToUse: the E-Web, the gunship's cannon)
    bool     enclosed;          // its gunner sits inside it (the gunship's ball turret): you sit inside the ball, on its
                                // turning axis and up over the gun, where you see out over it ("Inside the gunship's ball
                                // turret"); off, hidden as the game hides it in its own view, your eyes at the game's eye
    float    turnRate;          // how fast it turns (radians a second, smoothed): the ball's motor felt in your hands
    bool     fpView;            // the game's own first-person view of it (the AT-TE's cannon, "AT-TE cannon in first
                                // person"): hidden, its first-person gun and arms drawn where the game puts them, you at the
                                // game's eye, the gun turned to where you aim (your head or your gun hand) - no hands on it
    bool     fpMoving;          // ...turning to your aim now (it starts past 0.6 degrees off, stops within 0.15)
    float    fpUpAt;            // ..."AT-TE view height" as your seat was taken (changed: the seat taken afresh)
    double   humT;              // ...felt last
    bool     bonesChecked, bonesOK, camOK;   // its pivots and Camera bone looked for (once a session)
    int      baseYaw;           // the turret's own yaw as of the last tick (a Wookiee cannon turns as it runs its rail)
    float    sY, sP;            // the game's Yaw / Pitch sense against ours (+1 / -1, checked as it turns)
    int      scoreY, scoreP;
    bool     lockY, lockP;
    float    lastYaw, lastPitch, cmdY, cmdP;
    bool     haveLast;
    bool     restoreLN; int lny, lnp;   // its LastNewYaw / Pitch as our ChangeAngle left them (the game's own zero call after)
    TuHand   h[2];
    unsigned shots;             // its shots counted so far (UE2_TurretShots)
    double   recoilT, buzzT;
    bool     heavy;             // a big gun: a long kick per shot
    bool     laser;             // a beam (the gunship's): no shots to count - felt while it fires
    bool     parallel;          // its first-person gun fires along the gun from its muzzle (E-Web, gunship) - not at the
                                // crosshair's point: the crosshair goes on that line
    bool     fireOffset;        // ...fires from the game's eye plus FPFireOffset (the sonic cannon): that offset set to its muzzle
    FVector  gameEye;           // the game's eye, as of the last view
    bool     haveGameEye;
    uint64_t gunFrame; bool gunOK; V3 Py, Pp, F, R, U;
    void*    mzA; unsigned mzMaskA; void* mzB; unsigned mzMaskB;   // which of the muzzle bones the two models have
} g_tu = {};
static const float kTuU16 = 32768.0f / kPi;        // turret units (Yaw / Pitch) per radian
// The game's own gunner on a turret (CloneCommandoSPSet TurretSitBreathe / TurretStandBreathe), from the commando mesh's
// origin - its feet: the turret's pawnAttach bone puts the gunner's middle CollisionHeight above it, and the mesh's origin
// is 89.9 below its middle - forward, right, up. Its eyes (the head bone + 6 forward, 11 up, as the game's own eye height
// sits over that bone standing) are your seat; its hands' grip points (weaponAttach_L / _R) are the gun's handles.
static const float kTuEye[2][3]     = { { -12.0f, 0.0f, 162.4f }, { -25.4f, 0.0f, 69.7f } };          // standing, sitting
static const float kTuHand[2][2][3] = { { { 50.4f, -25.1f, 156.6f }, { 50.4f, 25.2f, 157.7f } },    // standing: left, right
                                        { { 42.3f,  -8.9f,  58.7f }, { 42.9f, 10.0f,  58.3f } } };  // sitting
static const float kTuMeshDrop = 89.9f;
static bool TuHandle(int k, V3& out);               // the gunner's left (0) / right (1) hand on the gun, as it is now

bool  UE2_GetBoneLocation(void* actor, const char* bone, FVector& out);
bool  UE2_GetBoneRotation(void* actor, const char* bone, FRotator& out);
void  UE2_TurretWatch(void* pawn);
unsigned UE2_TurretShots();
unsigned VR_RecenterCount();

static V3 TuV(const FVector& v) { return v3(v.X, v.Y, v.Z); }
static bool TuBone(void* a, const char* bone, V3& out)    // its world place, false if it hasn't that bone (the engine answers
{                                                         // the mesh's origin for a bone it hasn't - as for a made-up name)
    FVector b, none;
    if (!a || !UE2_GetBoneLocation(a, bone, b) || b.X != b.X || !UE2_GetBoneLocation(a, "rcvr_no_such_bone", none)) return false;
    if (fabsf(b.X - none.X) < 0.01f && fabsf(b.Y - none.Y) < 0.01f && fabsf(b.Z - none.Z) < 0.01f) return false;
    out = TuV(b);
    return true;
}
static void TuAxes(const FRotator& r, V3& X, V3& Y, V3& Z)    // the game's GetAxes
{
    float p = (float)(int16_t)(r.Pitch & 0xFFFF) * kRotToRad, y = (float)(int16_t)(r.Yaw & 0xFFFF) * kRotToRad,
          l = (float)(int16_t)(r.Roll & 0xFFFF) * kRotToRad;
    float cp = cosf(p), sp = sinf(p), cy = cosf(y), sy = sinf(y), cr = cosf(l), sr = sinf(l);
    X = v3(cp * cy, cp * sy, sp);
    Y = v3(sr * sp * cy - cr * sy, sr * sp * sy + cr * cy, -sr * cp);
    Z = v3(-(cr * sp * cy + sr * sy), cy * sr - cr * sp * sy, cr * cp);
}
static bool TuBase(V3& L, V3& X, V3& Y, V3& Z)                 // the turret's own frame (its Location / Rotation)
{
    int lo, ro;
    if (!g_tu.t || !UE2_ActorOffsets(lo, ro) || IsBadReadPtr((uint8_t*)g_tu.t + lo, 12) || IsBadReadPtr((uint8_t*)g_tu.t + ro, 12)) return false;
    L = TuV(*(FVector*)((uint8_t*)g_tu.t + lo));
    TuAxes(*(FRotator*)((uint8_t*)g_tu.t + ro), X, Y, Z);
    return L.x == L.x;
}
static V3 TuToBase(V3 d, V3 X, V3 Y, V3 Z) { return v3(dot(d, X), dot(d, Y), dot(d, Z)); }
static V3 TuFromBase(V3 b, V3 X, V3 Y, V3 Z) { return add(add(mul(X, b.x), mul(Y, b.y)), mul(Z, b.z)); }
// The gun as it is: its yaw pivot, its pitch pivot, and its frame - F along it (its Camera bone: where the game looks and
// aims from it), R level to its right (the pitch axis), U = F x R. Read from its bones; cached for the frame.
static bool TuReadGun(bool fresh)
{
    if (!g_tu.t || !UE2_IsLive(g_tu.t)) { g_tu.gunOK = false; return false; }
    uint64_t f = VR_FrameIndex();
    if (!fresh && g_tu.gunOK && g_tu.gunFrame == f) return true;
    FVector py, pp; FRotator cr;
    V3 L, X, Y, Z;
    if (!g_tu.bonesChecked) {                              // (its pivots and Camera bone really there: once a turret)
        g_tu.bonesChecked = true; V3 q;
        g_tu.bonesOK = TuBone(g_tu.t, "pivotYaw", q) && TuBone(g_tu.t, "pivotPitch", q);
        g_tu.camOK = TuBone(g_tu.t, "Camera", q);
        if (!g_tu.camOK) Log("Turret: the %s has no Camera bone - its pitch pivot's turn is used for its aim", g_tu.cls);
    }
    bool camOK = g_tu.camOK;
    if (!g_tu.bonesOK || !TuBase(L, X, Y, Z) || !UE2_GetBoneLocation(g_tu.t, "pivotYaw", py) || !UE2_GetBoneLocation(g_tu.t, "pivotPitch", pp) ||
        !UE2_GetBoneRotation(g_tu.t, camOK ? "Camera" : "pivotPitch", cr) || py.X != py.X || pp.X != pp.X) { g_tu.gunOK = false; return false; }
    V3 Fx, Fy, Fz; TuAxes(cr, Fx, Fy, Fz);
    V3 Fw = norm(Fx);
    V3 Rw = cross(Z, Fw);                                   // level, to its right (up x forward)
    if (len(Rw) < 0.05f) Rw = g_tu.gunOK ? g_tu.R : Y;      // (pointing straight up or down: keep the last)
    Rw = norm(Rw);
    g_tu.Py = TuV(py); g_tu.Pp = TuV(pp); g_tu.F = Fw; g_tu.R = Rw; g_tu.U = cross(Fw, Rw);
    g_tu.gunOK = g_tu.F.x == g_tu.F.x;
    g_tu.gunFrame = f;
    return g_tu.gunOK;
}
static V3 TuGunLocal(V3 P) { V3 d = sub(P, g_tu.Pp); return v3(dot(d, g_tu.F), dot(d, g_tu.R), dot(d, g_tu.U)); }
static V3 TuGunDirLocal(V3 d) { return v3(dot(d, g_tu.F), dot(d, g_tu.R), dot(d, g_tu.U)); }
static V3 TuGunPoint(V3 g) { return add(g_tu.Pp, add(add(mul(g_tu.F, g.x), mul(g_tu.R, g.y)), mul(g_tu.U, g.z))); }
static V3 TuGunDir(V3 g) { return add(add(mul(g_tu.F, g.x), mul(g_tu.R, g.y)), mul(g_tu.U, g.z)); }

static bool Turret_Active()
{
    return g_tu.t && g_cfg.turrets && Motion_Active() && !VR_InScreenMode() && !g_scriptedNow && !g_calib &&
           GetTickCount() - g_tu.tickMs < 400;
}
bool Motion_OnTurret() { return Turret_Active(); }
static bool Turret_FPView() { return Turret_Active() && g_tu.fpView; }
static bool Turret_Holding(int i) { return Turret_Active() && g_tu.h[i].hold; }
static bool Turret_HoldingAny() { return Turret_Holding(0) || Turret_Holding(1); }

// The glove where a hand has hold of the gun (gun frame, as it is now); false when that hand doesn't hold it.
static bool Turret_GlovePose(int i, V3& p, V3& X, V3& Y, V3& Z)
{
    if (!Turret_Holding(i) || !TuReadGun(false)) return false;
    const TuHand& h = g_tu.h[i];
    p = TuGunPoint(h.rP); X = norm(TuGunDir(h.rX)); Y = norm(TuGunDir(h.rY)); Z = norm(TuGunDir(h.rZ));
    return true;
}
// The glove as it would be without the gun (the controller's pose, trims and offsets) - as GetHandsNow has it.
static bool TuBareGlove(int i, V3& p, V3& X, V3& Y, V3& Z)
{
    Hand& h = g_hand[i];
    if (!h.grip.valid || !h.aim.valid) return false;
    bool left = (i == 0) != g_cfg.leftHanded;
    V3 F = ToWorldDir(h.aim.F), R = ToWorldDir(h.aim.R), U = ToWorldDir(h.aim.U);
    float sgn = left ? -1.0f : 1.0f;
    if (g_cfg.handPitch) { F = RotAxis(F, R, g_cfg.handPitch * kDeg); U = RotAxis(U, R, g_cfg.handPitch * kDeg); }
    if (g_cfg.handYaw)   { F = RotAxis(F, U, sgn * g_cfg.handYaw * kDeg); R = RotAxis(R, U, sgn * g_cfg.handYaw * kDeg); }
    if (g_cfg.handRoll)  { R = RotAxis(R, F, sgn * g_cfg.handRoll * kDeg); U = RotAxis(U, F, sgn * g_cfg.handRoll * kDeg); }
    X = F; Z = left ? mul(R, -1.0f) : R; Y = left ? U : mul(U, -1.0f);
    p = ToWorldPos(h.grip.pos);
    p = add(p, mul(add(add(mul(F, g_cfg.handOffsetFwd), mul(Z, g_cfg.handOffsetOut)), mul(U, g_cfg.handOffsetUp)), g_cfg.worldScale));
    return true;
}

// Its properties (offsets found once).
enum { TP_YAW, TP_PITCH, TP_MINYAW, TP_MAXYAW, TP_MINPITCH, TP_MAXPITCH, TP_SPEED, TP_LASTNY, TP_LASTNP, TP_N };
static int TuOff(int k)
{
    static int off[TP_N]; static bool init = false;
    if (!init) {
        init = true;
        static const char* nm[TP_N] = { "Yaw", "Pitch", "MinYaw", "MaxYaw", "MinPitch", "MaxPitch", "Speed", "LastNewYaw", "LastNewPitch" };
        for (int i = 0; i < TP_N; ++i) { off[i] = UE2_PropOffsetIn("Turret", nm[i]); if (off[i] < 0x30 || off[i] > 0x2000) off[i] = -1; }
    }
    return off[k];
}
static int* TuIntP(int k) { int o = TuOff(k); return (o > 0 && g_tu.t && !IsBadWritePtr((uint8_t*)g_tu.t + o, 4)) ? (int*)((uint8_t*)g_tu.t + o) : nullptr; }
static int TuInt(int k) { int* p = TuIntP(k); return p ? *p : 0; }
static bool TuPropBool(void* t, const char* name)
{
    int o; uint32_t m;
    if (!UE2_BoolProp("Turret", name, o, m) || IsBadReadPtr((uint8_t*)t + o, 4)) return false;
    return (*(uint32_t*)((uint8_t*)t + o) & m) != 0;
}
static void* MachineOf(void* pc)
{
    static int off = -2;
    if (off == -2) { off = UE2_PropOffsetIn("Controller", "Machine"); if (off < 0x30 || off > 0x2000) off = -1; }
    if (off < 0 || !pc || IsBadReadPtr((uint8_t*)pc + off, 4)) return nullptr;
    void* m = *(void**)((uint8_t*)pc + off);
    return (m && UE2_IsLive(m)) ? m : nullptr;
}
static void TuOrbitRange()                         // how far the stick may turn you round it from here: as far as it turns
{
    int yaw = TuInt(TP_YAW), mn = TuInt(TP_MINYAW), mx = TuInt(TP_MAXYAW);
    g_tu.orbit = 0.0f;
    g_tu.orbitMin = (float)(mn - yaw) / kTuU16 - 15.0f * kDeg;
    g_tu.orbitMax = (float)(mx - yaw) / kTuU16 + 15.0f * kDeg;
}

static void TuRelease(int i, const char* why)
{
    if (!g_tu.h[i].hold) return;
    g_tu.h[i].hold = false;
    Buzz(i, 800, 0.015);
    static int logs = 0;
    if (logs++ < 30) Log("Turret: %s hand let go of the gun (%s)", i == 1 ? "gun" : "other", why);
}
static void TuGrab(int i)
{
    V3 p, X, Y, Z;
    if (!g_tu.seated || !TuReadGun(true) || !TuBareGlove(i, p, X, Y, Z)) return;
    TuHand& h = g_tu.h[i];
    h.g = TuGunLocal(ToWorldPos(g_hand[i].grip.pos));     // the point it took (gun frame): it follows the controller
    h.od = TuGunDirLocal(ToWorldDir(g_hand[i].aim.F));    // ...and the way it points (turns the gun near a pivot's axis)
    h.rP = TuGunLocal(p); h.rX = TuGunDirLocal(X); h.rY = TuGunDirLocal(Y); h.rZ = TuGunDirLocal(Z);   // ...and the glove on it
    h.handle = -1;
    if (!g_tu.enclosed || g_cfg.gunshipBall) {   // near one of the gun's handles (where the game's gunner holds it): the glove goes onto it
        float best = 0.15f * g_cfg.worldScale;
        for (int k = 0; k < 2; ++k) {
            V3 hp;
            if (!TuHandle(k, hp)) continue;
            float d = len(sub(hp, p));
            if (d < best) { best = d; h.handle = k; h.rP = TuGunLocal(hp); }
        }
    }
    h.farT = 0.0; h.lostT = 0.0; h.hold = true;
    Buzz(i, 2500, 0.025); BuzzLater(i, 0.04, 900, 0.02);
    Snd(g_cfg.sndGrab);
    static int logs = 0;
    if (logs++ < 30) Log("Turret: %s hand took hold of the gun %.0f units %s its pitch pivot, %.0f %s, %.0f %s%s", i == 1 ? "gun" : "other",
                         fabsf(h.g.x), h.g.x < 0 ? "behind" : "in front of", fabsf(h.g.y), h.g.y < 0 ? "left" : "right",
                         fabsf(h.g.z), h.g.z < 0 ? "below" : "above",
                         h.handle == 0 ? " - the glove on its left handle" : h.handle == 1 ? " - the glove on its right handle" : "");
}

static void TuSetHidden(bool hide)                 // the turret shown (as the game's behind view has it) or hidden
{
    static int off = -2; static uint32_t mask = 0;
    if (off == -2 && !UE2_BoolProp("Actor", "bHidden", off, mask)) off = -1;
    if (off < 0 || !g_tu.t || IsBadWritePtr((uint8_t*)g_tu.t + off, 4)) return;
    uint32_t* w = (uint32_t*)((uint8_t*)g_tu.t + off);
    if (hide) *w |= mask; else *w &= ~mask;
}
// The gunner's spot on the turret as it is now: the commando mesh's origin (its feet) and the spot's axes (pawnAttach).
static bool TuGunnerFrame(V3& feet, V3& X, V3& Y, V3& Z)
{
    FRotator r;
    if (!g_tu.t || !TuBone(g_tu.t, "pawnAttach", feet) || !UE2_GetBoneRotation(g_tu.t, "pawnAttach", r)) return false;
    TuAxes(r, X, Y, Z);
    static int offCH = -2;
    if (offCH == -2) { offCH = UE2_PropOffsetIn("Actor", "CollisionHeight"); if (offCH < 0x28 || offCH > 0x2000) offCH = -1; }
    float ch = 84.0f;                                      // (the commando's)
    if (offCH > 0 && g_viewActor && !IsBadReadPtr((uint8_t*)g_viewActor + offCH, 4)) {
        float c = *(float*)((uint8_t*)g_viewActor + offCH);
        if (c > 30.0f && c < 200.0f) ch = c;
    }
    feet = add(feet, mul(Z, ch - kTuMeshDrop));
    return true;
}
static bool TuHandle(int k, V3& out)                // the gunner's left (0) / right (1) hand on the gun, as it is now
{
    V3 f, X, Y, Z;
    if (!TuGunnerFrame(f, X, Y, Z)) return false;
    const float* h = kTuHand[g_tu.sit ? 1 : 0][k];
    out = add(f, add(add(mul(X, h[0]), mul(Y, h[1])), mul(Z, h[2])));
    return true;
}
static bool Turret_NoBody() { return Turret_Active() && (g_tu.sit || !g_cfg.turretBody || g_tu.fpView); }
// Shown while its VR controls are on and working; hidden (the game's own first-person view) otherwise - while you're on it.
static void Turret_Visibility(void* pc)
{
    if (!g_tu.t || !UE2_IsLive(g_tu.t) || MachineOf(pc) != g_tu.t) return;   // (got off: as the game has it)
    bool show = g_cfg.turrets && Motion_Active() && !VR_InScreenMode() && !g_calib && !g_scriptedNow && (!g_tu.enclosed || g_cfg.gunshipBall) &&
                !g_tu.fpView;                          // (its own first-person view: hidden, as the game has it)
    TuSetHidden(!show);
}
static void TuBegin(void* pc, void* t)
{
    memset(&g_tu, 0, sizeof(g_tu));
    g_tu.t = t; g_tu.sY = g_tu.sP = 1.0f; g_tu.tickMs = GetTickCount();
    g_tu.recenter = VR_RecenterCount();
    UE2_ClassName(t, g_tu.cls, sizeof(g_tu.cls));
    g_tu.heavy = strstr(g_tu.cls, "Missile") || strstr(g_tu.cls, "Heavy") || strstr(g_tu.cls, "Sonic") || strstr(g_tu.cls, "ATTE");
    g_tu.laser = strstr(g_tu.cls, "Gunship") != nullptr;
    int minY = TuInt(TP_MINYAW), maxY = TuInt(TP_MAXYAW), minP = TuInt(TP_MINPITCH), maxP = TuInt(TP_MAXPITCH);
    int yaw0 = TuInt(TP_YAW), pitch0 = TuInt(TP_PITCH);
    g_tu.speed = TuInt(TP_SPEED);
    g_tu.sit = TuPropBool(t, "SitToUse");
    g_tu.enclosed = !strcmp(g_tu.cls, "GunshipCannon");
    g_tu.fpView = g_cfg.atteFirstPerson && !strcmp(g_tu.cls, "ATTEWalkerCannon");
    g_tu.noYawLimit = TuPropBool(t, "bUnlimitedYaw");
    g_tu.unlimited = g_tu.noYawLimit || maxY - minY >= 65000;
    TuOrbitRange();
    {   int lo, ro; if (UE2_ActorOffsets(lo, ro)) g_tu.baseYaw = ((FRotator*)((uint8_t*)t + ro))->Yaw; }
    g_weaponSeenMs = 0;                                    // (the gun you had out is put away: it isn't in your hand)
    UE2_TurretWatch(g_viewActor);
    g_tu.shots = UE2_TurretShots();
    float was = g_bodyYaw;
    if (TuReadGun(true)) g_bodyYaw = WrapPi(atan2f(g_tu.F.y, g_tu.F.x) - HeadRoomYaw());   // face the way the gun points
    Log("Turret: on the %s - yaw %+.0f deg (limits %+.0f..%+.0f%s), pitch %+.0f deg (%+.0f..%+.0f), turns %.0f deg/s (x %.2f in VR)%s",
        g_tu.cls, yaw0 / kTuU16 / kDeg, minY / kTuU16 / kDeg, maxY / kTuU16 / kDeg, g_tu.unlimited ? ", all the way round" : "",
        pitch0 / kTuU16 / kDeg, minP / kTuU16 / kDeg, maxP / kTuU16 / kDeg, g_tu.speed / kTuU16 / kDeg, g_cfg.turretSpeed,
        g_tu.sit ? ", sitting (no full body while you sit)" :
        g_cfg.turretBody ? ", standing (the full body drawn: \"Full body on turrets\")" : ", standing (only your gloves drawn, no full body)");
    if (g_tu.fpView)
        Log("Turret: in its own first-person view, as in the game (\"AT-TE cannon in first person\") - it turns to where %s, at its own "
            "speed; either trigger fires, the use button gets off (your view turned %+.0f deg to face along it)",
            g_cfg.atteAim == 1 ? "your gun hand points" : "you look", WrapPi(g_bodyYaw - was) / kDeg);
    else
        Log("Turret: your view turned %+.0f deg to face along the gun; squeeze a grip on it to take hold - either trigger fires, the use "
            "button gets off", WrapPi(g_bodyYaw - was) / kDeg);
}
static void TuEnd(const char* why)
{
    if (!g_tu.t) return;
    UE2_TurretWatch(nullptr);
    Log("Turret: off the %s (%s)", g_tu.cls, why);
    memset(&g_tu, 0, sizeof(g_tu));
    g_tuStrafe = 0.0f;
}
// The engine freed objects: a level gone, or the turret with it - nothing of it is kept.
static void Turret_ObjectsFreed(bool levelGone)
{
    if (!g_tu.t) return;
    if (levelGone || !UE2_IsLive(g_tu.t)) { TuEnd(levelGone ? "the level changed" : "the turret is gone"); return; }
    if (g_tu.mzA && !UE2_IsLive(g_tu.mzA)) g_tu.mzA = nullptr;
    if (g_tu.mzB && !UE2_IsLive(g_tu.mzB)) g_tu.mzB = nullptr;
}

// The muzzles' middle of an actor (the first-person gun, or the turret): which of the names it has is found once.
static const char* const kTuMuzzles[] = { "muzzle", "muzzle1", "muzzle2", "muzzle3", "muzzle4", "muzzle_l", "muzzle_r",
                                          "muzzle_t_l", "muzzle_t_r", "muzzle_b_l", "muzzle_b_r" };
static int TuMuzzleCentre(void* a, void*& cacheA, unsigned& cacheMask, V3& centre)
{
    int lo, ro;
    if (!a || !UE2_IsLive(a) || !UE2_ActorOffsets(lo, ro) || IsBadReadPtr((uint8_t*)a + lo, 12)) return 0;
    const int n = (int)(sizeof(kTuMuzzles) / sizeof(kTuMuzzles[0]));
    if (cacheA != a) {                                     // which of them it has (a missing bone answers the mesh's origin)
        cacheA = a; cacheMask = 0;
        for (int k = 0; k < n; ++k) { V3 q; if (TuBone(a, kTuMuzzles[k], q)) cacheMask |= 1u << k; }
        char cn[64] = ""; UE2_ClassName(a, cn, sizeof(cn));
        char list[160] = ""; int m = 0;
        for (int k = 0; k < n; ++k) if (cacheMask & (1u << k)) m += snprintf(list + m, sizeof(list) - m, "%s%s", m ? ", " : "", kTuMuzzles[k]);
        Log("Turret: %s's muzzles: %s", cn, m ? list : "none found");
    }
    V3 s = v3(0, 0, 0); int c = 0;
    for (int k = 0; k < n; ++k) {
        if (!(cacheMask & (1u << k))) continue;
        FVector b;
        if (UE2_GetBoneLocation(a, kTuMuzzles[k], b) && b.X == b.X) { s = add(s, TuV(b)); ++c; }
    }
    if (c) centre = mul(s, 1.0f / c);
    return c;
}
// The overlay the game draws while you're on a turret is its first-person gun: not drawn (the turret itself is shown),
// and moved so its muzzles are the real gun's - its next shots leave from there.
static bool TuFPClass(void* w)                     // the turrets' first-person "weapons"
{
    char c[48] = "";
    if (!w || !UE2_ClassName(w, c, sizeof(c))) return false;
    static const char* const k[] = { "EWebTurret", "GeoTurret", "HeavyTurret", "MissileTurret", "WookieeTurret", "GunshipTurret", "ATTEWalkerTurret" };
    for (const char* n : k) if (!strcmp(c, n)) return true;
    return false;
}
int Motion_TurretOverlay(void* actor, void** turret, void** base)
{
    if (!Turret_Active() || !actor || actor != PawnWeapon()) return 0;
    *turret = g_tu.t; *base = nullptr;
    if (g_tu.fpView) return 2;                             // its own first-person view: drawn where the game puts it
    V3 a, b;
    int lo, ro;
    if (TuFPClass(actor) && UE2_ActorOffsets(lo, ro) && TuMuzzleCentre(actor, g_tu.mzA, g_tu.mzMaskA, a) &&
        TuMuzzleCentre(g_tu.t, g_tu.mzB, g_tu.mzMaskB, b)) {
        V3 d = sub(b, a);
        float dl = len(d);
        if (dl > 0.5f && dl < 3000.0f) {                   // its muzzles onto the real gun's: the next shots leave from there
            V3 L = add(TuV(*(FVector*)((uint8_t*)actor + lo)), d);
            struct { FVector v; int ret; uint8_t pad[32]; } pl = {}; pl.v.X = L.x; pl.v.Y = L.y; pl.v.Z = L.z;
            if (!UE2_CallFunction(actor, "SetLocation", &pl)) *(FVector*)((uint8_t*)actor + lo) = pl.v;
            static int logs = 0;
            if (logs < 3) {
                ++logs;
                V3 a2; float left = TuMuzzleCentre(actor, g_tu.mzA, g_tu.mzMaskA, a2) ? len(sub(b, a2)) : -1.0f;
                Log("Turret: its first-person gun moved %.0f units, onto the real gun's muzzles (%.1f units off them now)", dl, left);
            }
        }
    }
    return 1;
}

// Your seat: the game's eye when you got on (or recentred on it), fitted so your head is there - your room's origin on
// the turret from then on (in the turret's own frame, so a gun on a rail carries you along). The view's camera is put so
// that your head is where your seat has it (the crouch lift and height offset the view adds are taken back out).
bool Motion_TurretCamera(FVector& loc)
{
    if (!Turret_Active() || g_tu.ticks < 2) return false;
    V3 L, X, Y, Z;
    if (!TuBase(L, X, Y, Z)) return false;
    g_tu.gameEye = loc; g_tu.haveGameEye = true;
    float ws = g_cfg.worldScale;
    if (!g_tu.seated) {
        float P[3];
        if (!VR_HeadLocal(P) || !TuReadGun(false)) return false;
        if (!g_cfg.positionalTracking) P[0] = P[1] = P[2] = 0.0f;           // (the view doesn't follow your head: nor does the seat)
        else if (g_cfg.invertPosition) { P[0] = -P[0]; P[1] = -P[1]; P[2] = -P[2]; }
        // Your eyes where the gun's handles (the game's gunner's hands on it) are a comfortable reach ahead of you and a
        // little below - the game's own gunner leans into the gun, its hands 0.65-0.7 m from its eyes: out of reach
        // standing upright. (The game's eye is wherever it put the gunner's body to hide it: on top of one gun, two
        // metres over another.)
        // Inside the gunship's ball turret: on its yaw axis, so the ball turns round you, and up over its pitch pivot (the
        // ball's middle) by two thirds of the yaw pivot's height over it - 49 units, 0.5 m, on its model. From there you
        // see out over the gun's mount through the canopy along the gun at any pitch: lower, the gun's own body is in the
        // way (straight along it, wholly), higher the ball's top; and its grips are 0.45 m ahead, 0.55 m below. (Off: the
        // game's eye, the ball hidden as the game hides it in its own view.)
        // Its own first-person view (the AT-TE's cannon): the game's eye, raised by "AT-TE view height" - its first-person
        // cannon is drawn where the game puts it (in front of the game's eye), so raising you lowers it in your view. Your
        // head is put there as you get on, as at any turret: how high you stand or sit in your room doesn't move it.
        V3 eye = TuV(loc), feet, gX, gY, gZ;
        bool fp = g_tu.fpView;
        float fpUp = 0.0f;
        if (fp) { fpUp = fmaxf(-0.3f, fminf(0.6f, g_cfg.atteViewUp)) * ws; eye = add(eye, mul(Z, fpUp)); g_tu.fpUpAt = g_cfg.atteViewUp; }
        bool ball = !fp && g_tu.enclosed && g_cfg.gunshipBall;
        float ballUp = 0.0f;
        if (ball) {
            float h = len(sub(g_tu.Py, g_tu.Pp));
            if (!(h > 20.0f && h < 400.0f)) h = 74.4f;
            ballUp = 0.66f * h;
            eye = add(g_tu.Pp, mul(Z, ballUp));
        }
        bool own = !fp && !g_tu.enclosed && TuGunnerFrame(feet, gX, gY, gZ);
        float gameReach = 0.0f;                             // (the game's gunner's: for the log)
        bool byHandles = false;
        if (own) {
            V3 fl = sub(gX, mul(Z, dot(gX, Z)));            // (its level forward)
            if (len(fl) < 0.2f) fl = X;
            fl = norm(fl);
            V3 rl = cross(Z, fl);
            const float* e = kTuEye[g_tu.sit ? 1 : 0];
            eye = add(feet, add(add(mul(fl, e[0]), mul(rl, e[1])), mul(Z, e[2])));
            V3 hl, hr;
            if (TuHandle(0, hl) && TuHandle(1, hr)) {
                V3 mid = mul(add(hl, hr), 0.5f);
                gameReach = len(sub(mid, eye)) / ws;
                float reach = 0.45f * ws, drop = (g_tu.sit ? 0.25f : 0.20f) * ws;
                eye = add(sub(mid, mul(fl, reach)), mul(Z, drop));
                byHandles = true;
            }
        }
        V3 head = mul(RotYaw(v3(P[0], P[1], P[2]), g_bodyYaw), ws);
        V3 O = sub(eye, head);
        g_tu.seatB = TuToBase(sub(O, L), X, Y, Z);
        g_tu.pivB = TuToBase(sub(g_tu.Py, L), X, Y, Z);
        g_tu.seated = true;
        TuOrbitRange();
        V3 sB = TuToBase(sub(eye, L), X, Y, Z), gB = TuToBase(sub(TuV(loc), L), X, Y, Z), pB = TuToBase(sub(g_tu.Pp, L), X, Y, Z);
        V3 hB = v3(0, 0, 0), hw;
        if (TuHandle(1, hw)) hB = TuToBase(sub(hw, L), X, Y, Z);
        char what[200];
        if (fp) {
            snprintf(what, sizeof(what), "its own first-person view: your eyes at the game's eye%s", "");
            if (fabsf(fpUp) >= 0.5f) snprintf(what, sizeof(what), "its own first-person view: your eyes %.0f cm %s the game's eye (its cannon %s in your view)",
                                              fabsf(fpUp) / ws * 100.0f, fpUp > 0 ? "over" : "under", fpUp > 0 ? "lower" : "higher");
        } else if (ball) {
            V3 hl, hr, fl = sub(g_tu.F, mul(Z, dot(g_tu.F, Z)));
            fl = len(fl) > 0.2f ? norm(fl) : X;
            if (TuHandle(0, hl) && TuHandle(1, hr)) {
                V3 d = sub(mul(add(hl, hr), 0.5f), eye);
                snprintf(what, sizeof(what), "inside its ball: on its turning axis, %.2f m over its middle (you see out over the gun), "
                         "its grips %.2f m ahead of your eyes and %.2f m below", ballUp / ws, dot(d, fl) / ws, -dot(d, Z) / ws);
            } else snprintf(what, sizeof(what), "inside its ball: on its turning axis, %.2f m over its middle (you see out over the gun)", ballUp / ws);
        } else snprintf(what, sizeof(what), "%s",
            g_tu.enclosed ? "inside its ball: your eyes at the game's eye, the ball hidden (as the game hides it)" :
            byHandles ? (g_tu.sit ? "sitting, its handles 0.45 m ahead of your eyes and 0.25 m below" :
                                    "standing, its handles 0.45 m ahead of your eyes and 0.20 m below") :
            own ? (g_tu.sit ? "the seated gunner's eyes" : "the standing gunner's eyes") : "no gunner's spot on it: the game's eye");
        Log("Turret: your seat - %s, at %.0f fwd, %.0f right, %.0f up of the turret (the game's eye %.0f, %.0f, %.0f; its pitch pivot "
            "%.0f, %.0f, %.0f; its right handle %.0f, %.0f, %.0f); your head was %.2f m from where you recentred",
            what, sB.x, sB.y, sB.z, gB.x, gB.y, gB.z, pB.x, pB.y, pB.z, hB.x, hB.y, hB.z, sqrtf(P[0] * P[0] + P[1] * P[1] + P[2] * P[2]));
        if (byHandles) Log("Turret: (the game's own gunner has them %.2f m from its eyes - it leans into the gun)", gameReach);
    }
    V3 O = add(L, TuFromBase(g_tu.seatB, X, Y, Z));
    float lift = Motion_CameraLift(loc);
    float h = VR_HeightOffsetM() * ws;
    loc.X = O.x; loc.Y = O.y; loc.Z = O.z - lift - h;
    return true;
}

// The right stick while you hold the gun: you're turned round the turret (its yaw pivot), the gun with you - as far as
// the gun turns, so it stays in your hands. Returns the turn actually made.
static float Turret_Orbit(float d)
{
    if (!Turret_HoldingAny() || !g_tu.seated || d == 0.0f) return d;
    if (!g_tu.unlimited) {
        float o = g_tu.orbit + d;
        if (o > g_tu.orbitMax) o = g_tu.orbitMax;
        if (o < g_tu.orbitMin) o = g_tu.orbitMin;
        d = o - g_tu.orbit;
    }
    g_tu.orbit += d;
    V3 r = sub(g_tu.seatB, g_tu.pivB);
    g_tu.seatB = add(g_tu.pivB, RotYaw(r, d));
    return d;
}

// Grips take hold of the gun and let go (the grip setting's way: hold, or squeeze again to let go). A moment's lost
// tracking doesn't let go; the menu being open leaves holds as they are.
static void Turret_Input(float)
{
    if (!g_tu.t || !Turret_Active() || Menu_IsOpen() || g_tu.fpView) return;   // (first-person view: no hands on it)
    Edge* grip[2] = { &eLGrip, &eRGrip };
    double now = NowSec();
    for (int i = 0; i < 2; ++i) {
        TuHand& h = g_tu.h[i];
        if (g_cfg.gripMode == 1) {
            if (grip[i]->pressed) { if (h.hold) TuRelease(i, "squeezed again"); else TuGrab(i); }
        } else {
            if (grip[i]->pressed && !h.hold) TuGrab(i);
            if (!grip[i]->down && h.hold) TuRelease(i, "grip let go");
        }
        if (h.hold && !g_hand[i].grip.valid) {
            if (h.lostT <= 0.0) h.lostT = now;
            else if (now - h.lostT > 1.0) TuRelease(i, "controller lost");
        } else h.lostT = 0.0;
    }
}
static bool Turret_LeftFires() { return (Turret_Holding(0) || Turret_FPView()) && eLTrig.down; }
static void Turret_Stick(float lx)                 // the left stick on a turret: a rail gun's run (none with the menu open)
{
    float a = fabsf(lx);
    g_tuStrafe = (Turret_Active() && !Menu_IsOpen() && a > 0.2f) ? (lx > 0 ? 1.0f : -1.0f) * fminf(1.0f, (a - 0.2f) / 0.7f) : 0.0f;
}

// The IK: the yaw (about the turret's up through its yaw pivot) and pitch (about the gun's level right axis through its
// pitch pivot, nose up +) that best bring the gun points g[k] (gun frame) to the world points H[k] - for each axis the
// least-squares turn over the hands. Near a pivot's axis a hand's angle there means little: within Rmin of it, that hand
// counts for nothing on that axis (fading in over the next Rmin).
static void TuFK(float dPsi, float dTh, V3 up, V3& Fc, V3& Rc, V3& Uc, V3& Ppc)
{
    V3 nR = mul(g_tu.R, -1.0f);
    Fc = RotAxis(RotAxis(g_tu.F, nR, dTh), up, dPsi);
    Rc = RotAxis(g_tu.R, up, dPsi);
    Uc = RotAxis(RotAxis(g_tu.U, nR, dTh), up, dPsi);
    Ppc = add(g_tu.Py, RotAxis(sub(g_tu.Pp, g_tu.Py), up, dPsi));
}
// Each hand's turn about the axis: as a lever (the point it took, round to where it is) where it's far enough from the axis
// to be one, and as the turn of the hand itself (the way the controller points, against the way it pointed on the gun)
// where it isn't - side handles on a gun's trunnions tilt it as your wrists turn. Weighted across the hands; near the axis
// with the controller pointing along it neither counts, and the turn fades out.
static float TuAxisTurn(const V3* A, const V3* B, const V3* Dg, const V3* Df, int n, V3 axis, float Rmin)
{
    auto turn = [](V3 a, V3 b, V3 ax) { return atan2f(dot(cross(a, b), ax), dot(a, b)); };
    float num = 0.0f, den = 0.0f;
    for (int k = 0; k < n; ++k) {
        V3 a = sub(A[k], mul(axis, dot(A[k], axis))), b = sub(B[k], mul(axis, dot(B[k], axis)));
        float w = fminf(1.0f, fmaxf(0.0f, (fminf(len(a), len(b)) - Rmin) / Rmin));
        V3 dg = sub(Dg[k], mul(axis, dot(Dg[k], axis))), df = sub(Df[k], mul(axis, dot(Df[k], axis)));
        float q = fminf(1.0f, fmaxf(0.0f, (fminf(len(dg), len(df)) - 0.2f) / 0.3f));
        if (w > 0.0f) num += w * turn(a, b, axis);
        if (q > 0.0f && w < 1.0f) num += (1.0f - w) * q * turn(dg, df, axis);
        den += w + (1.0f - w) * q;
    }
    if (den <= 1e-4f) return 0.0f;
    return num / den * fminf(1.0f, den);
}
static void TuSolve(const V3* g, const V3* H, const V3* od, const V3* D, int n, V3 up, float Rmin, float& dPsi, float& dTh)
{
    dPsi = 0.0f; dTh = 0.0f;
    V3 A[2], B[2], Dg[2];
    for (int it = 0; it < 2; ++it) {
        V3 Fc, Rc, Uc, Ppc;
        TuFK(dPsi, dTh, up, Fc, Rc, Uc, Ppc);
        for (int k = 0; k < n; ++k) {                      // yaw
            A[k] = sub(add(Ppc, add(add(mul(Fc, g[k].x), mul(Rc, g[k].y)), mul(Uc, g[k].z))), g_tu.Py);
            B[k] = sub(H[k], g_tu.Py);
            Dg[k] = add(add(mul(Fc, od[k].x), mul(Rc, od[k].y)), mul(Uc, od[k].z));
        }
        dPsi += TuAxisTurn(A, B, Dg, D, n, up, Rmin);
        TuFK(dPsi, dTh, up, Fc, Rc, Uc, Ppc);
        for (int k = 0; k < n; ++k) {                      // pitch
            A[k] = add(add(mul(Fc, g[k].x), mul(Rc, g[k].y)), mul(Uc, g[k].z));
            B[k] = sub(H[k], Ppc);
            Dg[k] = add(add(mul(Fc, od[k].x), mul(Rc, od[k].y)), mul(Uc, od[k].z));
        }
        dTh += TuAxisTurn(A, B, Dg, D, n, mul(Rc, -1.0f), Rmin);
    }
}

// Every game tick, before the game's own (PlayerManningTurret.PlayerMove: it turns the gun by the mouse, then looks
// along it): on a turret or not; the gun turned to your hands; its shots felt.
static void Turret_Tick(void* pc, float dt, bool scripted)
{
    void* t = nullptr;
    if (g_cfg.turrets && !scripted && strstr(g_ctrlState, "ManningTurret")) {
        t = MachineOf(pc);
        if (t && !ObjIs(t, "Turret") && !ObjIs(t, "Cannon")) t = nullptr;
    }
    if (t != g_tu.t) {
        if (g_tu.t) {
            bool stillOn = UE2_IsLive(g_tu.t) && MachineOf(pc) == g_tu.t;   // (got off: the game cleared its Machine)
            if (stillOn && !t) TuSetHidden(true);           // (still on it the game's way: hidden from you again, as it has it)
            TuEnd(!stillOn ? "got off" : scripted ? "the game took over" : "turret controls turned off");
        }
        if (t) TuBegin(pc, t);
    }
    if (!g_tu.t) return;
    g_tu.tickMs = GetTickCount();
    ++g_tu.ticks;
    g_tu.restoreLN = false;
    {   // "AT-TE cannon in first person" changed while you're on it: the other way from now on
        bool fp = g_cfg.atteFirstPerson && !strcmp(g_tu.cls, "ATTEWalkerCannon");
        if (fp != g_tu.fpView) {
            g_tu.fpView = fp; g_tu.fpMoving = false;
            TuRelease(0, "view changed"); TuRelease(1, "view changed");
            g_tu.seated = false;                           // (its VR controls: your seat taken afresh)
            Log("Turret: %s", fp ? "now in its own first-person view, as in the game" : "now shown, to take in your hands");
        }
        if (g_tu.fpView && g_tu.seated && g_tu.fpUpAt != g_cfg.atteViewUp) {   // "AT-TE view height" changed: there at once
            g_tu.seated = false;
            Log("Turret: your eyes %.0f cm over the game's eye now (\"AT-TE view height\")", g_cfg.atteViewUp * 100.0f);
        }
    }
    if (!(dt > 0.0f && dt < 0.25f)) dt = 0.016f;
    if (g_tu.recenter != VR_RecenterCount()) {             // recentred: the seat taken afresh where your head is now
        g_tu.recenter = VR_RecenterCount();
        g_tu.seated = false; g_tu.reface = true;
        TuRelease(0, "recentred"); TuRelease(1, "recentred");
        Log("Turret: recentred - your seat is taken again where your head is now, facing along the gun");
    }
    int lo, ro;
    float baseTurn = 0.0f;
    if (UE2_ActorOffsets(lo, ro) && !IsBadReadPtr((uint8_t*)g_tu.t + ro, 12)) {   // the turret itself turned (a rail): you with it
        int yaw = ((FRotator*)((uint8_t*)g_tu.t + ro))->Yaw;
        int d = (int16_t)((yaw - g_tu.baseYaw) & 0xFFFF);
        g_tu.baseYaw = yaw;
        if (d) { baseTurn = (float)d * kRotToRad; g_bodyYaw = WrapPi(g_bodyYaw + baseTurn); }
    }
    if (!TuReadGun(true)) {
        static int logs = 0;
        if (logs++ < 3) Log("Turret: the %s's pivots (pivotYaw, pivotPitch) or its Camera bone can't be read - it can't be turned by hand", g_tu.cls);
        return;
    }
    V3 L, X, Y, Z;
    if (!TuBase(L, X, Y, Z)) return;
    if (g_tu.reface) { g_tu.reface = false; g_bodyYaw = WrapPi(atan2f(g_tu.F.y, g_tu.F.x) - HeadRoomYaw()); }
    // the turret's own Tick turning it (a turret still resetting after its last gunner, or one the level is shutting down,
    // which then puts you off): left to it, not fought
    const char* tst = UE2_StateName(g_tu.t);
    bool ownTurn = tst && (!_stricmp(tst, "Resetting") || !_stricmp(tst, "Disabled"));
    {   // which way the game's Yaw / Pitch turn it: checked against how it turned for what we asked last tick
        float yawNow = atan2f(g_tu.F.y, g_tu.F.x), pitchNow = asinf(fmaxf(-1.0f, fminf(1.0f, dot(g_tu.F, Z))));
        if (g_tu.haveLast && !ownTurn) {
            float dY = WrapPi(yawNow - g_tu.lastYaw - baseTurn), dP = pitchNow - g_tu.lastPitch;
            auto check = [](float cmd, float got, int& score, bool& lock, float& sense, const char* what) {
                if (lock || fabsf(cmd) < 0.003f || fabsf(got) < 0.0008f) return;
                score += (cmd * got > 0.0f) ? 1 : -1;
                if (score >= 10) { lock = true; Log("Turret: its %s turns the way it's asked", what); }
                if (score <= -5) { sense = -sense; score = 0; Log("Turret: its %s turned the other way from what was asked - corrected", what); }
            };
            check(g_tu.cmdY, dY, g_tu.scoreY, g_tu.lockY, g_tu.sY, "yaw");
            check(g_tu.cmdP, dP, g_tu.scoreP, g_tu.lockP, g_tu.sP, "pitch");
        }
        if (g_tu.haveLast) {                                   // how fast it's turning (smoothed)
            float rY = WrapPi(yawNow - g_tu.lastYaw - baseTurn) / dt, rP = (pitchNow - g_tu.lastPitch) / dt;
            float r = sqrtf(rY * rY + rP * rP);
            if (!(r == r) || r > 50.0f) r = 0.0f;
            g_tu.turnRate += (r - g_tu.turnRate) * fminf(1.0f, dt * 12.0f);
        }
        g_tu.lastYaw = yawNow; g_tu.lastPitch = pitchNow; g_tu.haveLast = true;
        g_tu.cmdY = g_tu.cmdP = 0.0f;
    }
    // the hands on it: the points they took, to where they are
    int n = 0; V3 G[2], H[2], OD[2], D[2]; int hi[2];
    float ws = g_cfg.worldScale;
    double now = NowSec();
    for (int i = 0; i < 2; ++i) {
        TuHand& h = g_tu.h[i];
        if (!h.hold || !g_hand[i].grip.valid) continue;
        G[n] = h.g; H[n] = ToWorldPos(g_hand[i].grip.pos); OD[n] = h.od;
        D[n] = g_hand[i].aim.valid ? ToWorldDir(g_hand[i].aim.F) : TuGunDir(h.od);   // (no pointing: as it was on the gun)
        hi[n] = i; ++n;
    }
    bool catching = false, stuck = false;
    // The gun turned by (dPsi about its yaw axis, dTh up) radians through its own ChangeAngle: at most its Speed (x "Turret
    // turning speed") a second, and within its limits as it stands (so ChangeAngle never meets them: it would stop its
    // turning sound each tick).
    auto turnBy = [&](float dPsi, float dTh) {
        float mul2 = fmaxf(0.25f, fminf(4.0f, g_cfg.turretSpeed));
        struct { float y, p, dt; uint8_t pad[64]; } ca = {};
        ca.y = dPsi * kTuU16 * g_tu.sY; ca.p = dTh * kTuU16 * g_tu.sP; ca.dt = dt * mul2;
        float lim = (g_tu.speed > 0 ? (float)g_tu.speed : 10000.0f) * ca.dt;
        {
            int* yawP = TuIntP(TP_YAW); int* pitchP = TuIntP(TP_PITCH);
            int* mnY = TuIntP(TP_MINYAW); int* mxY = TuIntP(TP_MAXYAW); int* mnP = TuIntP(TP_MINPITCH); int* mxP = TuIntP(TP_MAXPITCH);
            float y0 = ca.y, p0 = ca.p;
            if (!g_tu.noYawLimit && yawP && mnY && mxY) ca.y = fmaxf((float)(*mnY - *yawP), fminf((float)(*mxY - *yawP), ca.y));
            if (pitchP && mnP && mxP) ca.p = fmaxf((float)(*mnP - *pitchP), fminf((float)(*mxP - *pitchP), ca.p));
            stuck = fabsf(ca.y - y0) > 1.0f || fabsf(ca.p - p0) > 1.0f;
        }
        catching = fabsf(ca.y) > lim || fabsf(ca.p) > lim;    // (still swinging round at full speed)
        g_tu.cmdY = g_tu.sY * ca.y / kTuU16; g_tu.cmdP = g_tu.sP * ca.p / kTuU16;
        if (fabsf(ca.y) >= 1.0f || fabsf(ca.p) >= 1.0f) {
            static bool warned = false;
            if (!UE2_CallFunction(g_tu.t, "ChangeAngle", &ca) && !warned) { warned = true; Log("Turret: ChangeAngle not found - it can't be turned by hand"); }
            g_tu.gunOK = false;                                // (turned: read afresh)
            g_tu.lny = TuInt(TP_LASTNY); g_tu.lnp = TuInt(TP_LASTNP); g_tu.restoreLN = true;
        }
    };
    if (n && g_tu.seated && !ownTurn && !Menu_IsOpen()) {
        float dPsi, dTh;
        TuSolve(G, H, OD, D, n, Z, 0.10f * ws, dPsi, dTh);
        const float gain = 0.75f;                          // (a little short of the whole way each tick: steady)
        turnBy(dPsi * gain, dTh * gain);
    }
    // its own first-person view (the AT-TE's cannon): turned to where you aim - your head (where you look, as the game's
    // view does) or your gun hand (where it points) - from 0.6 degrees off, until it's within 0.15 (your head's own small
    // movements don't keep it hunting)
    if (g_tu.fpView && !ownTurn && !Menu_IsOpen()) {
        V3 Da; bool have = false;
        if (g_cfg.atteAim == 1) {
            if (g_hand[1].aim.valid) { Da = ToWorldDir(g_hand[1].aim.F); have = true; }
        } else {
            FVector hl; FRotator hr;
            if (VR_GetHeadView(hl, hr)) { V3 hy, hz; TuAxes(hr, Da, hy, hz); have = true; }
        }
        if (have && len(Da) > 0.5f && g_tu.F.x == g_tu.F.x) {
            Da = norm(Da);
            float yA = atan2f(dot(Da, Y), dot(Da, X)), yF = atan2f(dot(g_tu.F, Y), dot(g_tu.F, X));
            float pA = asinf(fmaxf(-1.0f, fminf(1.0f, dot(Da, Z)))), pF = asinf(fmaxf(-1.0f, fminf(1.0f, dot(g_tu.F, Z))));
            float dPsi = WrapPi(yA - yF), dTh = pA - pF;
            float off = sqrtf(dPsi * dPsi + dTh * dTh);
            if (!g_tu.fpMoving && off > 0.6f * kDeg) g_tu.fpMoving = true;
            else if (g_tu.fpMoving && off < 0.15f * kDeg) g_tu.fpMoving = false;
            if (g_tu.fpMoving) turnBy(dPsi * 0.75f, dTh * 0.75f);
            static int logs = 0;
            if (g_tu.fpMoving && logs++ < 1) Log("Turret: turning it to where %s", g_cfg.atteAim == 1 ? "your gun hand points" : "you look");
        }
    }
    // the gunship's ball turning: its motor felt in the hands on it - stronger the faster it turns
    if (g_tu.enclosed && g_cfg.gunshipBall && g_tu.turnRate > 0.30f && now - g_tu.humT > 0.02) {
        g_tu.humT = now;
        float k = fminf(1.0f, (g_tu.turnRate - 0.30f) / 2.2f);
        for (int i = 0; i < 2; ++i) if (g_tu.h[i].hold) BuzzAtLeast(i, (unsigned short)(260.0f + 700.0f * k), 0.035);
        static int logs = 0;
        if (!logs++) Log("Turret: the ball's motor felt in your hands while it turns");
    }
    // a hand pulled well away from where it holds the gun - the gun at its limit, or you walked off - lets go (not while
    // the gun is still swinging round to it)
    if (!Menu_IsOpen() && TuReadGun(false)) {             // (the menu open: holds stay as they are)
        for (int k = 0; k < n; ++k) {
            TuHand& h = g_tu.h[hi[k]];
            float off = len(sub(TuGunPoint(h.g), H[k]));
            if (off > 0.5f * ws && !catching) {
                if (h.farT <= 0.0) h.farT = now;
                else if (now - h.farT > (stuck ? 0.4 : 0.8)) TuRelease(hi[k], stuck ? "pulled past the gun's limit" : "pulled away from it");
            } else h.farT = 0.0;
        }
    }
    // the sonic cannon's first-person gun fires from the game's eye plus its FPFireOffset: that offset put at the real
    // gun's muzzle (the others fire from their own muzzle bones, moved onto it as they're drawn)
    {
        void* fp = PawnWeapon();
        char fcn[48] = "";
        if (fp) UE2_ClassName(fp, fcn, sizeof(fcn));
        g_tu.fireOffset = fp && !strcmp(fcn, "GeoTurret");
        g_tu.parallel = fp && (!strcmp(fcn, "EWebTurret") || !strcmp(fcn, "GunshipTurret"));
        if (g_tu.fireOffset && g_offFireOffset >= 0 && g_tu.haveGameEye && TuReadGun(false)) {
            V3 b;
            if (TuMuzzleCentre(g_tu.t, g_tu.mzB, g_tu.mzMaskB, b) && !IsBadWritePtr((uint8_t*)fp + g_offFireOffset, 12)) {
                V3 d = sub(b, TuV(g_tu.gameEye));
                FVector* fo = (FVector*)((uint8_t*)fp + g_offFireOffset);
                fo->X = dot(d, g_tu.F); fo->Y = dot(d, g_tu.R); fo->Z = dot(d, g_tu.U);
                static int logs = 0;
                if (!logs++) Log("Turret: the sonic cannon's shots start at its muzzle (%.0f units ahead of the game's eye)", len(d));
            }
        }
    }
    // a gun on a rail (a Wookiee cannon): the left stick runs it along its rail, about 4 m/s at a full push. Its own way
    // (ChangeLocation(int(DeltaTime * aStrafe))) steps pi/StrafeDelta x MovementSpeed radians, smaller as the push grows -
    // so the step is set here for that speed, and its strafe axis is left at nothing.
    if (g_tuStrafe != 0.0f && !ownTurn && strstr(g_tu.cls, "WookieeCannon")) {
        static int oR = -2, oA = -2, oM = -2;
        if (oR == -2) {
            auto look = [](const char* nm) { int o = UE2_PropOffsetIn("WookieeCannon", nm); return (o >= 0x30 && o < 0x2000) ? o : -1; };
            oR = look("TrackRadius"); oA = look("TrackAngle"); oM = look("MovementSpeed");
        }
        float tr = oR > 0 ? *(float*)((uint8_t*)g_tu.t + oR) : 0.0f, ta = oA > 0 ? *(float*)((uint8_t*)g_tu.t + oA) : 0.0f;
        float ms = oM > 0 ? *(float*)((uint8_t*)g_tu.t + oM) : 0.0f;
        if (tr > 1.0f && ta > 0.0f && ms > 0.0f) {
            float w = 380.0f * fabsf(g_tuStrafe) / tr;        // radians a second round its rail
            float sd = kPi * ms / fmaxf(1e-4f, w * dt);
            if (sd > 1.0e6f) sd = 1.0e6f;
            struct { int delta; uint8_t pad[64]; } cl = {};
            cl.delta = (g_tuStrafe > 0 ? 1 : -1) * (sd < 1.0f ? 1 : (int)lrintf(sd));
            static int logs = 0;
            if (UE2_CallFunction(g_tu.t, "ChangeLocation", &cl) && logs++ < 2) Log("Turret: running it along its rail (left stick)");
            g_tu.gunOK = false;
        }
    }
    // its shots: a kick in the hands on it, and the gun's own recoil
    unsigned s = UE2_TurretShots();
    if (s != g_tu.shots) {
        g_tu.shots = s;
        for (int i = 0; i < 2; ++i) {
            if (!g_tu.h[i].hold && !(i == 1 && !g_tu.h[0].hold)) continue;   // (no hands on it: the gun hand)
            if (g_tu.heavy) { Buzz(i, 3999, 0.11); BuzzLater(i, 0.12, 2200, 0.10); }
            else            { Buzz(i, 3999, 0.03); BuzzLater(i, 0.035, 1300, 0.025); }
        }
        if (now - g_tu.recoilT > 0.06) {
            g_tu.recoilT = now;
            struct { int seq, bone; float rate, start; int channel; uint8_t pad[32]; } pa = {};
            pa.seq = UE2_MakeName("Fire"); pa.bone = 0; pa.rate = 1.0f; pa.start = 0.0f; pa.channel = 4;
            static bool warned = false;
            if (!UE2_CallNative(g_tu.t, "PlayAnim", &pa) && !warned) { warned = true; Log("Turret: its Fire animation couldn't be played"); }
        }
    }
    if (g_tu.laser && now - g_tu.buzzT > 0.09) {           // the gunship's beam: felt while it fires
        void* fp = PawnWeapon();
        const char* st = fp ? UE2_StateName(fp) : nullptr;
        if (st && strstr(st, "Fir")) {
            g_tu.buzzT = now;
            for (int i = 0; i < 2; ++i) if (g_tu.h[i].hold || (i == 1 && !g_tu.h[0].hold)) Buzz(i, 1600, 0.06);
        }
    }
}
// After the game's tick: its own turn of the gun (the mouse's, zero in VR) left its LastNewYaw / LastNewPitch at zero, and
// two zeros in a row stop its turning sound - so they're put back to what our turn left (its sound plays out as it should).
static void Turret_AfterGameTick()
{
    if (!g_tu.t || !g_tu.restoreLN) return;
    g_tu.restoreLN = false;
    if (int* a = TuIntP(TP_LASTNY)) *a = g_tu.lny;
    if (int* b = TuIntP(TP_LASTNP)) *b = g_tu.lnp;
}

// The crosshair where the gun's shots go, coloured by what's there; the game's own turret crosshair taken out of the middle
// of your view. Most of its guns aim their shots at what the game's trace from its eye along the gun meets (that point);
// the E-Web and the gunship's beam fire straight along the gun from its muzzle (that far along that line).
static void Turret_Crosshair(void* pc)
{
    FVector none = { 0, 0, 0 };
    VR_SetReticleLock(0.0f, 0);
    if (!TuReadGun(false)) { VR_SetReticle(false, none, 0); return; }
    FVector hit; V3 p;
    bool haveHit = UE2_TargetLocation(pc, hit) && hit.X == hit.X;
    V3 m;
    if (g_tu.parallel && TuMuzzleCentre(g_tu.t, g_tu.mzB, g_tu.mzMaskB, m)) {
        float t = haveHit ? dot(sub(TuV(hit), m), g_tu.F) : 3000.0f;
        if (t < 40.0f) t = 40.0f;
        p = add(m, mul(g_tu.F, t));
    } else p = haveHit ? TuV(hit) : add(g_tu.Pp, mul(g_tu.F, 3000.0f));
    FVector pos = { p.x, p.y, p.z };
    uint32_t col = g_offTargetType >= 0 ? TargetColor(*((uint8_t*)pc + g_offTargetType)) : TargetColor(0);
    VR_SetReticle(g_cfg.crosshair, pos, col);
    void* was[2] = { g_hideMat[0], g_hideMat[1] };
    g_hideMat[1] = nullptr;
    void* fp = PawnWeapon();
    static void* fpW = nullptr; static void* fpM = nullptr;    // (the turret gun's own crosshair, taken off it)
    // the game's own hidden whether or not ours is drawn (Crosshair off: none at all), as on foot
    if (fp && g_offReticle >= 0 && !IsBadReadPtr((uint8_t*)fp + g_offReticle, 4)) {
        void** slot = (void**)((uint8_t*)fp + g_offReticle);
        if (fpW != fp) { fpW = fp; fpM = nullptr; }
        if (g_cfg.hideGameCrosshair) {
            if (*slot && UE2_IsLive(*slot)) {
                fpM = *slot; *slot = nullptr;
                char cn[64] = ""; UE2_ClassName(fpM, cn, sizeof(cn));
                Log("Turret: its crosshair (%s) taken out of the middle of your view - yours is where the gun points", cn);
            }
            g_hideMat[0] = fpM;
        } else {                                                // the game's back: put back on the gun
            if (!*slot && fpM && UE2_IsLive(fpM)) { *slot = fpM; Log("Turret: its own crosshair put back"); }
            fpM = nullptr;
            g_hideMat[0] = nullptr;
        }
    } else g_hideMat[0] = nullptr;
    if (was[0] != g_hideMat[0] || was[1] != g_hideMat[1]) ++g_hideGen;
}

// ======================================================================== the turret spawner (the - key's page: TURRETS)
// Any gun you can man, put down in front of you with you on it at once - to try them anywhere. Made as the level's own
// are (Actor.Spawn) and manned the game's way (Turret.UsedBy, what the use key calls); the use key gets you off as on any
// turret, back where you stood. One at a time: putting down another takes the last one away.
// Getting off: the game's LeaveTurret sets you down at the turret's first navigation point (NavPts[0], a spot the level's
// designers put by each of its turrets). One put down here has none, and the game would read that missing spot as the
// world's origin - so its list is given one entry, your own body: the game then leaves you where you are (on it), and
// RCVR puts you back where you stood.
bool  UE2_TraceLine(void* actor, const FVector& start, const FVector& end, FVector* hitLoc);
bool  UE2_FillEmptyObjArray(void* obj, int off, void* const* items, int n);

struct SptKind {
    const char* cls;
    float rear;      // its model's reach behind its middle (units, at DrawScale 1)
    float reach;     // ...the farthest its gun reaches round it as it turns
    float top;       // ...its height from its base
    float gunZ;      // ...its gun's height
};
// (measured on the models: EWebTurret, GeoTurret, GunshipTurret - its ball, not the arm it hangs from -, TranTurret,
//  WookieeTurret, WookieeHeavyTurret, ATTETurret)
static const SptKind kSptKinds[] = {
    { "EWebCannon",               70.0f,  161.0f,  134.0f,  100.0f },
    { "SonicTurret",             172.0f,  263.0f,  253.0f,  180.0f },
    { "GunshipCannon",           110.0f,  130.0f,  223.0f,  120.0f },
    { "TrandoshanMissileTurret", 201.0f,  201.0f,  337.0f,  250.0f },
    { "WookieeCannon",           100.0f,  167.0f,  312.0f,  240.0f },
    { "WookieeHeavyTurret",      120.0f,  147.0f,  266.0f,  230.0f },
    { "ATTEWalkerCannon",        183.0f, 1412.0f, 1141.0f, 1000.0f },
};

static struct {
    void*    t;            // the turret put down (null: none)
    char     cls[48];
    void*    pc;           // ...for this player controller
    unsigned gen;          // UE2_ObjectsGen as of the last look at it
    float    R, H;         // its collision cylinder
    float    floorZ;       // the floor it stands on
    int      phase;        // 0 nothing to do; 1 getting you off the turret you're on first; 2 put down - getting you on it
    int      want;         // (phase 1) the kSpawn entry wanted
    DWORD    phaseMs, nextTry;
    bool     settled;      // (phase 2) its base looked at: set onto the floor if it wasn't
    FVector  standAt;      // where you stood when it was put down
    bool     on;           // you're on it (as of the last tick)
    FVector  off;          // where you get off: where you stood before getting on
    FVector  free;         // where you stood, as of the last tick you were on no turret
    bool     haveFree;
} g_spt = {};

static int SptLook(const char* cls, const char* name) { int o = UE2_PropOffsetIn(cls, name); return (o >= 0x28 && o < 0x2000) ? o : -1; }
static int g_sptOffCR = -2, g_sptOffCH = -2, g_sptOffDS = -2, g_sptOffHealth = -2, g_sptOffGunner = -2, g_sptOffAmmo = -2;
static void SptOffsets()
{
    if (g_sptOffCR != -2) return;
    g_sptOffCR = SptLook("Actor", "CollisionRadius"); g_sptOffCH = SptLook("Actor", "CollisionHeight");
    g_sptOffDS = SptLook("Actor", "DrawScale");       g_sptOffHealth = SptLook("Pawn", "Health");
    g_sptOffGunner = SptLook("Turret", "Gunner");     g_sptOffAmmo = SptLook("Turret", "AmmoType");
}
static float SptFloat(void* obj, int off, float def)
{
    return (obj && off > 0 && !IsBadReadPtr((uint8_t*)obj + off, 4)) ? *(float*)((uint8_t*)obj + off) : def;
}
static void* SptPtr(void* obj, int off)
{
    if (!obj || off <= 0 || IsBadReadPtr((uint8_t*)obj + off, 4)) return nullptr;
    void* p = *(void**)((uint8_t*)obj + off);
    return (p && UE2_IsLive(p)) ? p : nullptr;
}
static bool SptLoc(void* a, FVector& out)
{
    int lo, ro;
    if (!a || !UE2_ActorOffsets(lo, ro) || IsBadReadPtr((uint8_t*)a + lo, 12)) return false;
    out = *(FVector*)((uint8_t*)a + lo);
    return out.X == out.X && fabsf(out.X) < 1e7f && fabsf(out.Y) < 1e7f && fabsf(out.Z) < 1e7f;
}
static bool SptMove(void* a, const FVector& v, bool noCheck)   // Actor.SetLocation(NewLocation, optional bNoCheck)
{
    struct { FVector v; int noCheck; int ret; uint8_t pad[32]; } p = {};
    p.v = v; p.noCheck = noCheck ? 1 : 0;
    return UE2_CallFunction(a, "SetLocation", &p) && p.ret;
}
static bool SptClear(void* a, const FVector& s, const FVector& e) { return !UE2_TraceLine(a, s, e, nullptr); }
static float SptDist2D(const FVector& a, const FVector& b) { float dx = a.X - b.X, dy = a.Y - b.Y; return sqrtf(dx * dx + dy * dy); }
static const SptKind* SptKindOf(const char* cls)
{
    for (const SptKind& k : kSptKinds) if (!strcmp(k.cls, cls)) return &k;
    return nullptr;
}
static bool SptIsTurret(void* m) { return m && (ObjIs(m, "Turret") || ObjIs(m, "Cannon")); }

// Where you face: your head's way in VR, the game's view otherwise.
static float SptFacing(void* pc)
{
    if (g_bodyYawInit && Motion_Active() && !VR_InScreenMode()) return WrapPi(g_bodyYaw + HeadRoomYaw());
    int lo, ro;
    if (pc && UE2_ActorOffsets(lo, ro) && !IsBadReadPtr((uint8_t*)pc + ro, 12))
        return (float)(int16_t)(((FRotator*)((uint8_t*)pc + ro))->Yaw & 0xFFFF) * kRotToRad;
    return 0.0f;
}

// Room for it at (x, y) on a floor at floorZ: -1 if it doesn't fit (a wall within its radius at its foot, its middle or
// its top, or a ceiling below its top), else in how many of 8 directions its gun would meet a wall as it turns.
static int SptRoom(void* a, float x, float y, float floorZ, float R, float H, float top, float reach, float gunZ)
{
    FVector s = { x, y, floorZ + 8.0f }, e = { x, y, floorZ + fmaxf(2.0f * H, top) + 8.0f };
    if (!SptClear(a, s, e)) return -1;
    const float hz[3] = { floorZ + 24.0f, floorZ + H, floorZ + 2.0f * H - 12.0f };
    for (int j = 0; j < 3; ++j)
        for (int k = 0; k < 8; ++k) {
            float an = (float)k * (kPi / 4.0f);
            FVector a0 = { x, y, hz[j] }, a1 = { x + cosf(an) * R, y + sinf(an) * R, hz[j] };
            if (!SptClear(a, a0, a1)) return -1;
        }
    int blocked = 0;
    for (int k = 0; k < 8; ++k) {
        float an = (float)k * (kPi / 4.0f);
        FVector g0 = { x, y, floorZ + gunZ }, g1 = { x + cosf(an) * reach, y + sinf(an) * reach, floorZ + gunZ };
        if (!SptClear(a, g0, g1)) ++blocked;
    }
    return blocked;
}

// Put it down in front of you - or as near that as there's room - facing away from you. Null: no room near you.
static void* SptPutDown(void* pc, void* pawn, const SptKind& k, void* cls)
{
    SptOffsets();
    FVector P;
    if (!SptLoc(pawn, P)) return nullptr;
    float pR = SptFloat(pawn, g_sptOffCR, 34.0f), pH = SptFloat(pawn, g_sptOffCH, 84.0f);
    if (!(pR > 5.0f && pR < 200.0f)) pR = 34.0f;
    if (!(pH > 20.0f && pH < 300.0f)) pH = 84.0f;
    void* def = UE2_DefaultObject(cls);
    float R = SptFloat(def, g_sptOffCR, 100.0f), H = SptFloat(def, g_sptOffCH, 100.0f), ds = SptFloat(def, g_sptOffDS, 1.0f);
    if (!(R > 5.0f && R < 2000.0f)) R = 100.0f;
    if (!(H > 5.0f && H < 2000.0f)) H = 100.0f;
    if (!(ds > 0.1f && ds < 10.0f)) ds = 1.0f;
    float rear = k.rear * ds, reach = k.reach * ds, top = k.top * ds, gunZ = k.gunZ * ds;
    float yaw0 = SptFacing(pc), myFloor = P.Z - pH;
    float d0 = fmaxf(R, rear) + pR + 16.0f;
    static const float kDir[] = { 0.0f, 25.0f, -25.0f, 50.0f, -50.0f, 80.0f, -80.0f, 120.0f, -120.0f, 180.0f };   // from where you face
    const int nDir = (int)(sizeof(kDir) / sizeof(kDir[0]));
    struct Cand { FVector c; float yaw, floorZ, dist; int blocked; };
    Cand c[2 * 10]; int n = 0;
    for (int di = 0; di < 2; ++di)
        for (int j = 0; j < nDir; ++j) {
            float dist = d0 * (di ? 1.4f : 1.0f), a = yaw0 + kDir[j] * kDeg;
            FVector C = { P.X + cosf(a) * dist, P.Y + sinf(a) * dist, P.Z };
            if (!SptClear(pawn, P, C)) continue;                                   // a wall between you and it
            FVector f0 = { P.X, P.Y, myFloor + 24.0f }, f1 = { C.X, C.Y, myFloor + 24.0f };
            if (!SptClear(pawn, f0, f1)) continue;                                 // ...or a low wall, a railing
            FVector from = { C.X, C.Y, P.Z + 40.0f };
            float fz = 0.0f;
            if (!UE2_TraceDown(pawn, from, pH + 40.0f + 96.0f, fz)) continue;      // no floor there
            if (fz < myFloor - 48.0f || fz > myFloor + 36.0f) continue;            // ...or not yours (a drop, a step up)
            int b = SptRoom(pawn, C.X, C.Y, fz, R, H, top, reach, gunZ);
            if (b < 0) continue;
            if (n < (int)(sizeof(c) / sizeof(c[0]))) c[n++] = { C, a, fz, dist, b };
        }
    if (!n) {
        Log("Turret spawner: no room for the %s near you (%.0f units round, %.0f high) - try somewhere more open", k.cls, fmaxf(R, rear), fmaxf(2.0f * H, top));
        return nullptr;
    }
    for (int tries = 0; tries < 4 && n > 0; ++tries) {
        int bi = 0;                                                    // the least cramped, the nearest to where you face
        for (int i = 1; i < n; ++i) if (c[i].blocked < c[bi].blocked) bi = i;
        Cand pick = c[bi];
        c[bi] = c[--n];                                                // (tried: not again)
        FVector L = { pick.c.X, pick.c.Y, pick.floorZ + H + 2.0f };
        FRotator r = { 0, ToRot(pick.yaw) & 0xFFFF, 0 };
        void* t = UE2_Spawn(pawn, cls, L, r);
        if (!t || !UE2_IsLive(t)) { Log("Turret spawner: the game didn't put the %s down there - trying another spot", k.cls); continue; }
        g_spt.R = R; g_spt.H = H; g_spt.floorZ = pick.floorZ;
        float rel = WrapPi(pick.yaw - yaw0) / kDeg, ar = fabsf(rel);   // (+: to your right - Unreal's yaw turns right)
        const char* side = rel > 0.0f ? "right" : "left";
        char where[48];
        if (ar < 1.0f) snprintf(where, sizeof(where), "in front of you");
        else if (ar <= 60.0f) snprintf(where, sizeof(where), "ahead, to your %s", side);
        else if (ar <= 100.0f) snprintf(where, sizeof(where), "to your %s", side);
        else if (ar <= 150.0f) snprintf(where, sizeof(where), "behind you, to the %s", side);
        else snprintf(where, sizeof(where), "behind you");
        Log("Turret spawner: the %s put down %.1f m away, %s, facing away from you (%.0f units round, %.0f high)%s", k.cls,
            pick.dist / g_cfg.worldScale, where, R, H,
            pick.blocked >= 5 ? " - cramped: its gun will go through walls as it turns" : pick.blocked ? " - its gun meets a wall turned some ways" : "");
        return t;
    }
    Log("Turret spawner: the game wouldn't put the %s down anywhere near you", k.cls);
    return nullptr;
}

// Its getting-off spot (NavPts[0]): your own body - see above. False if it can't be set (the turret is then taken away).
static bool SptNavPts(void* t, void* pawn)
{
    static int offN = -2, offC = -2;
    if (offN == -2) { offN = SptLook("Actor", "NavPts"); offC = SptLook("Actor", "NavPtClass"); }
    if (offN < 0 || offC != offN + 8 || IsBadReadPtr((uint8_t*)t + offN, 8)) {   // (the array isn't the 8 bytes it should be)
        Log("Turret spawner: Actor.NavPts not found as expected (+0x%X, next +0x%X)", offN, offC);
        return false;
    }
    void* data = *(void**)((uint8_t*)t + offN);
    uint32_t num = *(uint32_t*)((uint8_t*)t + offN + 4) & 0x1FFFFFFFu;
    if (num > 0 && data && !IsBadReadPtr(data, 4) && *(void**)data) return true;    // (it has one of its own)
    return UE2_FillEmptyObjArray(t, offN, &pawn, 1);
}

// The Wookiee cannon's rail: an arc ahead of it (TrackRadius round a point that far along its facing, TrackAngle of it),
// which it runs along wherever it is - through walls, put down anywhere. Kept to the stretch that's clear on each side.
static bool SptRailClear(void* a, const FVector& tc, float rad, float th0, float th1, float floorZ, float R, float H)
{
    float z = floorZ + H;
    FVector p0 = { tc.X + rad * cosf(th0), tc.Y + rad * sinf(th0), z }, p1 = { tc.X + rad * cosf(th1), tc.Y + rad * sinf(th1), z };
    if (!SptClear(a, p0, p1)) return false;
    const float hz[2] = { floorZ + 24.0f, floorZ + 2.0f * H - 12.0f };
    for (int j = 0; j < 2; ++j)
        for (int k = 0; k < 8; ++k) {
            float an = (float)k * (kPi / 4.0f);
            FVector a0 = { p1.X, p1.Y, hz[j] }, a1 = { p1.X + cosf(an) * R, p1.Y + sinf(an) * R, hz[j] };
            if (!SptClear(a, a0, a1)) return false;
        }
    float fz = 0.0f;
    return UE2_TraceDown(a, p1, H + 48.0f, fz) && fabsf(fz - floorZ) <= 24.0f;   // (the floor goes on, level)
}
static void SptRail(void* t)
{
    int oTC = SptLook("WookieeCannon", "TrackCenter"), oTR = SptLook("WookieeCannon", "TrackRadius"), oTA = SptLook("WookieeCannon", "TrackAngle");
    int oMin = SptLook("WookieeCannon", "MinTheta"), oMax = SptLook("WookieeCannon", "MaxTheta"), oCur = SptLook("WookieeCannon", "CurrentTheta");
    if (oTC < 0 || oTR < 0 || oTA < 0 || oMin < 0 || oMax < 0 || oCur < 0) { Log("Turret spawner: the Wookiee cannon's rail not found - it runs as the game has it"); return; }
    uint8_t* b = (uint8_t*)t;
    if (IsBadWritePtr(b + oMin, 4) || IsBadWritePtr(b + oMax, 4) || IsBadWritePtr(b + oTA, 4) || IsBadReadPtr(b + oTC, 12)) return;
    float rad = *(float*)(b + oTR), ang = *(float*)(b + oTA), cur = *(float*)(b + oCur), mn = *(float*)(b + oMin), mx = *(float*)(b + oMax);
    FVector tc = *(FVector*)(b + oTC);
    if (!(rad > 0.0f && ang > 0.0f) || cur != cur || mn != mn || mx != mx) return;   // (no rail)
    const float step = 4.0f * kDeg;
    float hi = cur, lo = cur;
    for (float th = cur + step; th <= mx + 1e-4f; th += step) { if (!SptRailClear(t, tc, rad, hi, th, g_spt.floorZ, g_spt.R, g_spt.H)) break; hi = th; }
    for (float th = cur - step; th >= mn - 1e-4f; th -= step) { if (!SptRailClear(t, tc, rad, lo, th, g_spt.floorZ, g_spt.R, g_spt.H)) break; lo = th; }
    *(float*)(b + oMax) = hi; *(float*)(b + oMin) = lo;
    // (its reset after you get off runs it back to MaxTheta less half its TrackAngle: where it was put down, so kept so)
    float ta = 2.0f * (hi - cur); *(float*)(b + oTA) = ta > 0.001f ? ta : 0.001f;
    Log("Turret spawner: its rail runs %.1f m one way and %.1f m the other - as far as it's clear (the game's: %.1f m each way); the left stick runs it",
        rad * (hi - cur) / g_cfg.worldScale, rad * (cur - lo) / g_cfg.worldScale, rad * (ang * 0.5f) / g_cfg.worldScale);
}

// Its base set onto the floor, once its bones are posed: the engine answers a bone the model hasn't with the model's
// origin - the foot of its base on all of these models. True once looked at (settled or not).
static bool SptSettle()
{
    void* t = g_spt.t;
    FVector o, py, L;
    if (!UE2_GetBoneLocation(t, "rcvr_no_such_bone", o) || !UE2_GetBoneLocation(t, "pivotYaw", py) || !SptLoc(t, L) || o.X != o.X || py.X != py.X) return false;
    if (fabsf(py.X - o.X) + fabsf(py.Y - o.Y) + fabsf(py.Z - o.Z) < 1.0f) return false;     // (not posed yet: every bone answers the same)
    float lim = 4.0f * g_spt.H + 200.0f;
    if (fabsf(o.X - L.X) > lim || fabsf(o.Y - L.Y) > lim || fabsf(o.Z - L.Z) > lim) return false;
    float gap = o.Z - g_spt.floorZ;                                        // (+: its base above the floor)
    if (fabsf(gap) < 4.0f) { Log("Turret spawner: its base is on the floor (%.0f units)", gap); return true; }
    if (fabsf(gap) > 0.6f * g_spt.H) { Log("Turret spawner: its model's origin %.0f units %s the floor - left as put down", fabsf(gap), gap > 0 ? "above" : "below"); return true; }
    FVector to = L; to.Z -= gap;
    bool ok = SptMove(t, to, true);
    Log("Turret spawner: its base was %.0f units %s the floor - %s", fabsf(gap), gap > 0 ? "above" : "below", ok ? "set down onto it" : "couldn't be moved");
    return true;
}

// The last one put down taken away (unless someone's on it).
static void SptRemove(const char* why)
{
    void* t = g_spt.t;
    g_spt.t = nullptr; g_spt.on = false; g_spt.phase = 0;
    if (!t || !UE2_IsLive(t)) return;
    SptOffsets();
    if (SptPtr(t, g_sptOffGunner)) { Log("Turret spawner: the %s is left where it is (someone's on it)", g_spt.cls); return; }
    void* ammo = SptPtr(t, g_sptOffAmmo);
    bool ok = UE2_Destroy(t);
    if (ok && ammo) UE2_Destroy(ammo);
    Log("Turret spawner: the %s %s (%s)", g_spt.cls, ok ? "taken away" : "couldn't be taken away", why);
}

// Put back where you stood, off it: the game left you on it (its NavPts[0] is you).
static void SptPutBack(void* pc, void* pawn)
{
    SptOffsets();
    if (!pawn) return;
    if (g_sptOffHealth > 0 && !IsBadReadPtr((uint8_t*)pawn + g_sptOffHealth, 4) && *(int*)((uint8_t*)pawn + g_sptOffHealth) <= 0) {
        Log("Turret spawner: off the %s - you're down: left where you are", g_spt.cls);
        return;
    }
    bool ok = SptMove(pawn, g_spt.off, false);
    const char* where = "back where you stood";
    if (!ok && g_spt.t && UE2_IsLive(g_spt.t)) {                        // (that spot taken: beside it, or in front)
        FVector L; int lo, ro;
        float pR = SptFloat(pawn, g_sptOffCR, 34.0f), pH = SptFloat(pawn, g_sptOffCH, 84.0f);
        if (SptLoc(g_spt.t, L) && UE2_ActorOffsets(lo, ro) && !IsBadReadPtr((uint8_t*)g_spt.t + ro, 12)) {
            float yaw = (float)(int16_t)(((FRotator*)((uint8_t*)g_spt.t + ro))->Yaw & 0xFFFF) * kRotToRad;
            static const float kAround[] = { 180.0f, 90.0f, -90.0f, 0.0f };
            static const char* const kWhere[] = { "behind it", "beside it", "beside it", "in front of it" };
            for (int i = 0; i < 4 && !ok; ++i) {
                float a = yaw + kAround[i] * kDeg, d = g_spt.R + pR + 24.0f;
                FVector to = { L.X + cosf(a) * d, L.Y + sinf(a) * d, g_spt.floorZ + pH + 4.0f };
                if ((ok = SptMove(pawn, to, false)) != false) where = kWhere[i];
            }
        }
    }
    TeleportNote(pc);                                                   // (not a teleport of the game's: your view stays as it is)
    Log("Turret spawner: off the %s - %s", g_spt.cls, ok ? where : "left where the game put you (no room to stand near it)");
}

static void SptBegin(void* pc, int n)
{
    const SpawnEntry& e = kSpawn[n];
    const SptKind* k = e.cls ? SptKindOf(e.cls) : nullptr;
    void* pawn = SpawnPawn(pc);
    if (!k || !pawn) return;
    char path[64]; snprintf(path, sizeof(path), "CTCharacters.%s", e.cls);
    void* cls = UE2_LoadClass(path);
    if (!cls) { Log("Turret spawner: %s - its class didn't load", path); Buzz(1, 500, 0.03); BuzzLater(1, 0.08, 500, 0.03); return; }
    SptRemove("another put down");
    FVector stand;
    if (!SptLoc(pawn, stand)) return;
    void* t = SptPutDown(pc, pawn, *k, cls);
    if (!t) { Buzz(1, 500, 0.03); BuzzLater(1, 0.08, 500, 0.03); return; }
    if (!SptNavPts(t, pawn)) {
        UE2_Destroy(t);
        Log("Turret spawner: where you'd get off it couldn't be set - taken away again (the game would drop you at the world's origin)");
        Buzz(1, 500, 0.03); BuzzLater(1, 0.08, 500, 0.03);
        return;
    }
    g_spt.t = t; g_spt.pc = pc; g_spt.gen = UE2_ObjectsGen();
    snprintf(g_spt.cls, sizeof(g_spt.cls), "%s", e.cls);
    g_spt.phase = 2; g_spt.phaseMs = g_spt.nextTry = GetTickCount(); g_spt.settled = false;
    g_spt.on = false; g_spt.standAt = stand;
    if (!strcmp(e.cls, "WookieeCannon")) SptRail(t);
}

// From the menu (on the game's tick).
static void SpawnTurret_Request(void* pc, int n)
{
    void* pawn = SpawnPawn(pc);
    if (!pawn) { Log("Turret spawner: no commando to put on it (not in a mission)"); Buzz(1, 500, 0.03); return; }
    if (g_spt.phase != 0) { Log("Turret spawner: still putting the last one down"); return; }
    void* m = MachineOf(pc);
    if (m && !SptIsTurret(m)) { Log("Turret spawner: not now - something has hold of you"); Buzz(1, 500, 0.03); return; }
    if (m) {                                                           // on a turret: off it first (the use key's way)
        char cn[48] = "?"; UE2_ClassName(m, cn, sizeof(cn));
        struct { void* u; uint8_t pad[32]; } p = {}; p.u = pawn;
        UE2_CallFunction(m, "UsedBy", &p);
        g_spt.phase = 1; g_spt.want = n; g_spt.phaseMs = GetTickCount();
        Log("Turret spawner: off the %s first", cn);
        return;
    }
    SptBegin(pc, n);
}

// Every game tick: what was put down still there, you on it or off it, putting you on it.
static void SpawnTurret_Tick(void* pc)
{
    static void* lastPC = nullptr;
    if (pc != lastPC) {                                                // another level (or controller): nothing of the last is kept
        lastPC = pc;
        g_spt.t = nullptr; g_spt.on = false; g_spt.phase = 0; g_spt.haveFree = false;
    }
    if (g_spt.t && g_spt.gen != UE2_ObjectsGen()) {                    // (freed objects: is that still the one put down?)
        char cn[48] = "";
        if (!UE2_IsLive(g_spt.t) || !UE2_ClassName(g_spt.t, cn, sizeof(cn)) || strcmp(cn, g_spt.cls)) {
            g_spt.t = nullptr; g_spt.on = false; if (g_spt.phase == 2) g_spt.phase = 0;
        }
    }
    g_spt.gen = UE2_ObjectsGen();
    if (!pc) return;
    void* pawn = SpawnPawn(pc);
    void* m = MachineOf(pc);
    if (g_spt.t) {
        if (m == g_spt.t) {
            if (!g_spt.on) {                                           // on it - its use key (put on it here sets this itself)
                g_spt.on = true;
                FVector L;
                if (g_spt.haveFree && SptLoc(g_spt.t, L) && SptDist2D(g_spt.free, L) < 4.0f * g_spt.R + 600.0f) g_spt.off = g_spt.free;
                else g_spt.off = g_spt.standAt;
            }
        } else if (g_spt.on) { g_spt.on = false; SptPutBack(pc, pawn); }
    }
    if (!m && pawn && SptLoc(pawn, g_spt.free)) g_spt.haveFree = true;   // (where you stand: where you'll get off, if you get on)
    if (g_spt.phase == 1) {                                            // getting you off the one you're on first
        if (!m) { g_spt.phase = 0; SptBegin(pc, g_spt.want); }
        else if (GetTickCount() - g_spt.phaseMs > 1500) { g_spt.phase = 0; Log("Turret spawner: the game didn't let you off the turret you're on"); Buzz(1, 500, 0.03); }
        return;
    }
    if (g_spt.phase != 2 || !g_spt.t || !pawn) return;
    if (m == g_spt.t) { g_spt.phase = 0; return; }                     // (on it already - the use key: UsedBy now would take you off)
    if (m) { g_spt.phase = 0; Log("Turret spawner: you're on another turret - the %s is left where it is", g_spt.cls); return; }
    DWORD now = GetTickCount();
    if (!g_spt.settled) {
        if (SptSettle() || now - g_spt.phaseMs > 500) g_spt.settled = true;   // (its base looked at - or not posed in time)
        else return;
    }
    if ((int)(now - g_spt.nextTry) < 0) return;
    g_spt.nextTry = now + 150;
    struct { void* u; uint8_t pad[32]; } p = {}; p.u = pawn;
    UE2_CallFunction(g_spt.t, "UsedBy", &p);                           // (Turret.UsedBy: on it if it's free and your gun can go)
    if (MachineOf(pc) == g_spt.t) {
        g_spt.phase = 0; g_spt.on = true; g_spt.off = g_spt.standAt;
        Snd(g_cfg.sndGrab); Buzz(1, 3999, 0.04); Buzz(0, 3999, 0.04);
        Log("Turret spawner: you're on the %s - the use button gets you off, back where you stood", g_spt.cls);
    } else if (now - g_spt.phaseMs > 3500) {
        g_spt.phase = 0;
        Log("Turret spawner: the game didn't put you on the %s (your gun busy?) - walk up to it and use it", g_spt.cls);
        Buzz(1, 500, 0.03); BuzzLater(1, 0.08, 500, 0.03);
    }
}

// For the menu: "on it" (you're on one of that kind), "put down" (the one put down is of that kind), or null.
static const char* SpawnTurret_Status(void* pc, const char* cls)
{
    void* m = MachineOf(pc);
    char cn[48] = "";
    if (m && UE2_ClassName(m, cn, sizeof(cn)) && !strcmp(cn, cls)) return "on it";
    if (g_spt.t && UE2_IsLive(g_spt.t) && !strcmp(g_spt.cls, cls)) return "put down";
    return nullptr;
}
