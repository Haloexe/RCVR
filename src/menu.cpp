// RCVR - in-headset settings menu (numpad +, or the right stick held in: motion.cpp... see Menu_* below).
//
// A SteamVR overlay panel that floats in front of you. It is drawn with GDI into a bitmap and
// copied into a D3D11 texture whenever something changes. While it is open, the controllers drive
// the menu instead of the game. Every change applies immediately and is saved to rcvr.ini.
#include "common.h"
#include <d3d11.h>
#include <stdio.h>
#include <math.h>
#include "openvr.h"

// from vr.cpp / motion.cpp
ID3D11Device*        VR_D3D11Device();
ID3D11DeviceContext* VR_D3D11Context();
vr::IVROverlay*      VR_OverlayIface();
void  VR_PlaceOverlay(vr::VROverlayHandle_t h, float dist, float drop, float sideDeg = 0.0f);
void  VR_Recenter();
bool* VR_TrackingFlag();
void  VR_SettingsChanged();
float* Motion_HeldWeaponScale(const char** name);
void  Motion_SaveHeldWeapon();
void  Motion_ToggleCalibration();
bool  Motion_CanCalibrate();
void  Motion_ResetHeldWeapon();
void  Motion_ResetModuleSpots();
void  Motion_SwallowButtons();
bool  RCVR_RenderSize(float scale, unsigned* w, unsigned* h);   // main.cpp: the game's picture at that Headset resolution
bool  RCVR_RenderSizeNow(unsigned* w, unsigned* h, int* state); // ...the one drawn now (0 in use, 1 coming, 2 next start)

// ------------------------------------------------------------------ items
enum ItemType { IT_HEADER, IT_FLOAT, IT_BOOL, IT_CHOICE, IT_ACTION };
struct Item {
    ItemType type;
    const char* label;
    const char* key;          // rcvr.ini key ([VR]); null = not saved here
    float* f; bool* b; int* i;
    float step, mn, mx;
    const char* fmt;          // printf for floats
    float show;               // display multiplier (e.g. 100 for metres -> cm)
    const char* const* choices; const int* values; int nChoices;
    void (*action)();
    const char* help;
    float* (*dynF)(const char** name);   // float whose address changes (held weapon)
    int spawn;                // weapon spawner page: entry + 1 (Motion_SpawnRequest), 0 = not one
};

static const char* const kStereoNames[] = { "Both eyes every frame", "Alternating eyes", "Mono (same image)" };
static const int         kStereoVals[]  = { 2, 1, 0 };
static const char* const kMoveNames[]   = { "Where you look", "Left controller" };
static const int         kMoveVals[]    = { 0, 1 };
static const char* const kGripNames[]   = { "Hold to keep it", "Squeeze to grab, again to let go" };
static const char* const kSkinNames[]   = { "Boss (RC-1138)", "Fixer (RC-1140)", "Scorch (RC-1262)", "Sev (RC-1207)", "Plain white", "The game's own" };
static const int         kSkinVals[]    = { 1, 2, 3, 4, 5, 0 };
static const int         kGripVals[]    = { 0, 1 };
static const char* const kBodyHandNames[] = { "Its own, guns fit", "Own, guns as now", "Gloves" };
static const int         kBodyHandVals[]  = { 1, 2, 0 };
static const char* const kStretchNames[] = { "Own length", "Up to 10% longer", "Up to 25% longer" };
static const int         kStretchVals[]  = { 0, 10, 25 };
static const char* const kPadNames[]    = { "Out of your face", "As the commando has them", "Hidden" };
static const int         kPadVals[]     = { 1, 0, 2 };
static const char* const kDrumNames[]   = { "None (5 rockets)", "1 (10 rockets)", "2 (15 rockets)", "3 (20 rockets)", "4 (25 rockets)" };
static const int         kDrumVals[]    = { 0, 1, 2, 3, 4 };
static const char* const kAtteAimNames[] = { "Your head", "Your gun hand" };
static const int         kAtteAimVals[]  = { 0, 1 };

static void ActRecenter()  { VR_Recenter(); }
static void ActCalibrate();
static void ActClose();
static void ActRecommended()
{
    g_cfg.stereoMode = 2; g_cfg.exactProjection = false; g_cfg.worldScale = 95.0f; g_cfg.ipdScale = 1.0f;
    g_cfg.viewTrim = 1.0f; g_cfg.positionalTracking = true; g_cfg.worldSize = 100.0f;
    // (v163: the test switches too - numpad 8 and 9 flip your head's movement and tilt, and save it)
    g_cfg.invertPosition = g_cfg.invertRoll = g_cfg.swapEyes = false;
    WritePrivateProfileStringA("VR", "InvertPosition", "0", g_iniPath);
    WritePrivateProfileStringA("VR", "InvertRoll", "0", g_iniPath);
    WritePrivateProfileStringA("VR", "SwapEyes", "0", g_iniPath);
    WritePrivateProfileStringA("VR", "WorldSize", "100.000", g_iniPath);
    WritePrivateProfileStringA("VR", "Stereo", "2", g_iniPath);
    WritePrivateProfileStringA("VR", "ExactProjection", "0", g_iniPath);
    WritePrivateProfileStringA("VR", "WorldScale", "95.000", g_iniPath);
    WritePrivateProfileStringA("VR", "IPDScale", "1.000", g_iniPath);
    WritePrivateProfileStringA("VR", "ViewTrim", "1.000", g_iniPath);
    WritePrivateProfileStringA("VR", "PositionalTracking", "1", g_iniPath);
    VR_SettingsChanged();
}
static void ActTracking()  { bool* t = VR_TrackingFlag(); if (t) *t = !*t; }
static void ActWeaponsPage();
static void ActBodyCal();
static void ActSignPage();

static Item g_items[] = {
    { IT_HEADER, "CROSSHAIR" },
    { IT_BOOL,   "Crosshair",              "Crosshair", 0, &g_cfg.crosshair, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0,
      "A ring and dot where your gun points, on what it points at. Its colour says what that is: red an enemy, green a squadmate (amber: hurt), cyan something to use or pick up. Off = no crosshair at all - aim down the barrel (the rocket launcher's lock-on ring still shows while it locks on)." },
    { IT_FLOAT,  "Crosshair size",         "CrosshairSize", &g_cfg.crosshairSize, 0, 0, 0.05f, 0.25f, 3.0f, "%.2f x", 1, 0, 0, 0, 0,
      "1.00 = normal. It looks the same size near and far. Smaller hides less of what you aim at; bigger is easier to find." },
    { IT_BOOL,   "Hide the game's crosshair", "HideGameCrosshair", 0, &g_cfg.hideGameCrosshair, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0,
      "The game's own crosshair sits in the middle of your view, where your head points - not where the gun points. On = it's hidden, with the crosshair above on or off. Off = it shows too." },

    { IT_HEADER, "VIEW" },
    { IT_ACTION, "Restore recommended view settings", 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, ActRecommended,
      "Both eyes, normal view at true-size zoom 1.00, head & hand scale 95, world size 100%, stereo strength 1.00, true-size angles, head tracking the right way round." },
    { IT_FLOAT,  "Headset resolution",     "RenderScale", &g_cfg.renderScale, 0, 0, 0.25f, 1.0f, 5.0f, "%.0f %%", 100, 0, 0, 0, 0,
      "How big the game draws each eye. 100% = the size of its window (or screen). Higher is sharper and works the graphics card harder. (A higher resolution in the game's own options counts too: this multiplies it.) Applies a moment after you stop changing it (the picture blinks once): the size beside it then says 'now'. Past your headset's own resolution (rcvr.log: \"SteamVR's size\") it gets little sharper." },
    { IT_FLOAT,  "World size",             "WorldSize", &g_cfg.worldSize, 0, 0, 2, 50, 200, "%.0f %%", 1, 0, 0, 0, 0,
      "How big the world feels. Above 100% you feel smaller (eyes lower and closer together), below 100% bigger." },
    { IT_FLOAT,  "Head & hand scale",      "WorldScale", &g_cfg.worldScale, 0, 0, 0.5f, 25, 160, "%.1f", 1, 0, 0, 0, 0,
      "Keep it at 95: that matches your real head and hands to the game's guns and bodies (units per metre). Lower makes the world look giant and your movements in it small (your aim stays on your gun's barrel at any setting). It doesn't fix a doubled HUD. To make the world feel bigger or smaller, change World size instead." },
    { IT_BOOL,   "Swap eyes (test)",       "SwapEyes", 0, &g_cfg.swapEyes, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0,
      "Test: if near things look wrong / magnified but far things look fine, see if this fixes it." },
    { IT_FLOAT,  "Stereo strength",        "IPDScale", &g_cfg.ipdScale, 0, 0, 0.05f, 0.3f, 2.0f, "%.2f x", 1, 0, 0, 0, 0,
      "Multiplies your real eye distance. 1.00 is true to life." },
    { IT_BOOL,   "Hide screen effects",    "HideFrameFx", 0, &g_cfg.hideFrameFx, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, "Skips the game's full-screen copy effects (shake ripples, healing glow) that show as a black square in VR." },
    { IT_BOOL,   "Game's helmet visor",    "GameVisor", 0, &g_cfg.gameVisor, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0,
      "On (the default): the game's own Helmet option works in VR - with it on, the HUD on the commando's 3D helmet visor, as in the game; with it off, the plain HUD. RCVR puts the visor in front of each eye and draws it at the headset's field of view, so it shouldn't double up or come out oversized (new: say if it does). Off: the HUD is drawn flat in the middle of your view, whatever the game's Helmet option says." },
    { IT_BOOL,   "Game's screen flashes and tints", "ScreenTint", 0, &g_cfg.screenTint, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0,
      "The game's white-outs, black-outs and colour tints (the prologue's scene changes and growth tank, an electric shock, death) in the headset, as the game mixes them into its picture." },
    { IT_BOOL,   "Night vision look",      "NightVision", 0, &g_cfg.nightVision, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0,
      "The helmet's low-light mode (right stick click) as the game shows it: black and white, with film grain. Off = only the game's fog change and headlamp." },
    { IT_BOOL,   "Night vision visor frame", "NightVisionVisor", 0, &g_cfg.nightVisionVisor, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0,
      "Night vision framed by the visor's window with its four arrows, as in the game. Off = night vision over the whole view." },
    { IT_FLOAT,  "Night vision brightness", "NightVisionBrightness", &g_cfg.nightVisionBright, 0, 0, 0.1f, 0.5f, 3.0f, "%.1f x", 1, 0, 0, 0, 0,
      "1.0 = as the game draws it." },
    { IT_BOOL,   "Game's vision blur",     "VisionBlur", 0, &g_cfg.visionBlur, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0,
      "With the game's Bloom or Blur on, its night vision, incapacitated view and zoom show a blurred copy of the picture - one the game makes a step after it uses it. In VR that gave each eye the OTHER eye's copy: night vision's depth was off, and the gun and your body showed twice. Off (recommended): the sharp picture, each eye's own. On: the game's blur, made from each eye's own picture - above 100% Headset resolution its samples land far apart and it shows everything four times over." },
    { IT_BOOL,   "Exact per-eye view",     "ExactProjection", 0, &g_cfg.exactProjection, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0,
      "Each eye gets the headset's exact view. After turning ON, reload a level (shaders are prepared at load). Set aside while the game's Bloom or Blur is on (they draw the view through passes this can't follow): the standard view is used then." },
    { IT_FLOAT,  "Zoom (only if exact view is off)", "ViewTrim", &g_cfg.viewTrim, 0, 0, 0.01f, 0.5f, 1.5f, "%.2f", 1, 0, 0, 0, 0,
      "1.00 = true-to-life angles." },
    { IT_FLOAT,  "HUD size",               "HudFov", &g_cfg.hudFov, 0, 0, 5, 0, 120, "%.0f deg", 1, 0, 0, 0, 0,
      "How wide the flat helmet HUD (squad health, your shield and health, ammo, prompts) is spread - the HUD you get with the game's Helmet option off, or Game's helmet visor off. Smaller = closer to the centre. 0 = as the game draws it. The game's 3D visor has its own: Visor size." },
    { IT_FLOAT,  "Visor size",             "VisorFov", &g_cfg.visorFov, 0, 0, 5, 0, 150, "%.0f deg", 1, 0, 0, 0, 0,
      "With the game's Helmet option on (Game's helmet visor): how big the commando's 3D visor is, sized so its HUD spans this much. 100 to start: its rim out round the edges of your view. Bigger puts the rim further out (bring the readouts back in with HUD width), smaller brings the whole visor in round the middle of your view. 84 or 0 = its own size." },
    { IT_FLOAT,  "Visor readouts' size",   "VisorHudSize", &g_cfg.visorHud, 0, 0, 5, 40, 100, "%.0f %%", 1, 0, 0, 0, 0,
      "With the game's Helmet option on: how big the readouts on the commando's visor are. Smaller brings them in from the edges of your view, sides, top and bottom alike; the visor's frame stays where it is (Visor size). Cut off at the edges? Lower this." },
    { IT_FLOAT,  "Visor height",           "VisorHeight", &g_cfg.visorHeight, 0, 0, 0.05f, 0.70f, 2.00f, "%.2f x", 1, 0, 0, 0, 0,
      "Vertical scale for the commando's 3D helmet visor. Raise above 1.00 to cover the taller vertical FOV of headsets like the Quest 3 without widening the sides." },
    { IT_FLOAT,  "HUD height",             "HudUp", &g_cfg.hudUp, 0, 0, 1, -20, 20, "%+.0f deg", 1, 0, 0, 0, 0,
      "Raises (+) or lowers (-) the helmet HUD - the game's helmet visor too. Raise it to bring the squad and ammo readouts at the bottom nearer your view." },
    { IT_BOOL,   "3D HUD and helmet",      "Hud3D", 0, &g_cfg.hud3D, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0,
      "On: each eye gets its own view of the HUD and the game's helmet visor, so they float in front of you at a distance you can set, like something real. Off (the default): both eyes see the same picture, as if it were very far away." },
    { IT_FLOAT,  "3D HUD: readouts' distance", "HudDistance", &g_cfg.hudDistance, 0, 0, 0.05f, 0.1f, 5.0f, "%.2f m", 1, 0, 0, 0, 0,
      "With 3D HUD on: how far off the HUD's readouts show. If they look double, or your eyes have to cross to read them, raise it." },
    { IT_FLOAT,  "3D HUD: helmet's distance", "HelmetDistance", &g_cfg.helmetDistance, 0, 0, 0.05f, 0.1f, 5.0f, "%.2f m", 1, 0, 0, 0, 0,
      "With 3D HUD on: how far off the frame of the game's helmet visor shows (its Visor / Helmet option). Nearer feels more like wearing it." },
    { IT_FLOAT,  "HUD width",              "HudWidth", &g_cfg.hudWidth, 0, 0, 5, 30, 150, "%.0f %%", 1, 0, 0, 0, 0,
      "Brings the HUD's left and right sides in towards the middle of your view (under 100%) or out (over), keeping its height. With the game's helmet visor its readouts move in on the visor: make the visor big enough with Visor size for its edges to go out of view, then bring the readouts in with this." },
    { IT_FLOAT,  "Squad icons inward",     "SquadHudInset", &g_cfg.squadHudInset, 0, 0, 1, 0, 25, "%.0f %%", 1, 0, 0, 0, 0,
      "Moves the bottom-left squad member panel (numbers, health bars, position and stance icons) inward toward the centre of your view, without squashing the rest of the visor." },
    { IT_BOOL,   "Fix visor squad icons",  "FixVisorIcons", 0, &g_cfg.fixVisorIcons, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0,
      "Keeps world-space squad command and marker visor icons un-squashed, fixes RCHDEngine's HD icon scaler in VR, and replaces RCR's mis-drawn CloneVisorIcons squad position icons (such as Sniper looking like Anti-Armor) with the crisp LargeVisorIcons_HD textures." },
    { IT_FLOAT,  "Flickering lamps",       "FlickerLights", &g_cfg.flickerLights, 0, 0, 10, 0, 100, "%.0f %%", 1, 0, 0, 0, 0,
      "Broken lamps: the game picks their brightness anew for every picture, so in VR each eye saw its own. Here both eyes see the same light, and it changes slowly. This is how far it swings: 0 = a steady light, 100% = from dark to bright." },
    { IT_CHOICE, "Stereo mode",            "Stereo", 0, 0, &g_cfg.stereoMode, 0, 0, 0, 0, 1, kStereoNames, kStereoVals, 3, 0,
      "Both eyes every frame is best. Mono is fastest." },
    { IT_BOOL,   "Head position tracking (6DoF)", "PositionalTracking", 0, &g_cfg.positionalTracking, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0,
      "Lean and move your head in the game." },
    { IT_BOOL,   "Multi-threaded VR output", "MultiThreaded", 0, &g_cfg.multiThread, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0,
      "Copying each eye to the headset, handing it to SteamVR and waiting for the next frame run on a second thread, beside the game. The game itself still runs on one thread." },
    { IT_BOOL,   "Menus at a steady pace", "ScreenPace", 0, &g_cfg.screenPace, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0,
      "The virtual screen (menus, loading screens) gets a new picture once every headset refresh, evenly, on RCVR's own clock, and SteamVR's frame hand-over runs on a thread of its own. Off: SteamVR's frame clock paces the menus." },
    { IT_BOOL,   "Laser pointer in menus", "LaserPointer", 0, &g_cfg.laserPointer, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0,
      "Point a controller at a menu - this one, or the game's own on the virtual screen - and pull its trigger to click. Here: point at a row to pick it, click a value's < > to change it (hold to keep going), and 'more above / below' to scroll. Pull the other controller's trigger to move the laser to that hand. The sticks, A and B work as before. Off = sticks and buttons only." },
    { IT_BOOL,   "GPU frame sharing (restart)", "GpuFrameSharing", 0, &g_cfg.gpuShare, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0,
      "Each eye goes to SteamVR on the graphics card instead of being copied through system memory - several ms faster a frame. Takes effect the next time you start the game. Turn off if the picture flickers or goes black." },
    { IT_ACTION, "Head tracking on / off", 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, ActTracking, "Also Scroll Lock." },
    { IT_ACTION, "Recenter view", 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, ActRecenter, "Look straight ahead first. Also F6." },

    { IT_HEADER, "MOVEMENT" },
    { IT_BOOL,   "Snap turning",           "SnapTurn", 0, &g_cfg.snapTurn, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, "Off = smooth turning." },
    { IT_FLOAT,  "Snap angle",             "SnapAngle", &g_cfg.snapAngle, 0, 0, 15, 15, 90, "%.0f deg", 1, 0, 0, 0, 0, 0 },
    { IT_FLOAT,  "Smooth turn speed",      "SmoothTurnSpeed", &g_cfg.smoothTurnSpeed, 0, 0, 10, 30, 400, "%.0f deg/s", 1, 0, 0, 0, 0, 0 },
    { IT_FLOAT,  "Move speed",             "MoveSpeed", &g_cfg.moveSpeed, 0, 0, 0.05f, 0.25f, 3.0f, "%.2f x", 1, 0, 0, 0, 0, 0 },
    { IT_CHOICE, "Move direction",         "MoveRelativeTo", 0, 0, &g_cfg.moveRelativeTo, 0, 0, 0, 0, 1, kMoveNames, kMoveVals, 2, 0,
      "Which way 'forward' on the left stick goes." },

    { IT_HEADER, "WEAPONS" },
    { IT_ACTION, "Weapon spawner (- key)", 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, ActWeaponsPage,
      "Any gun the commando can carry, grenades and full ammo, in any level. Also opens with the - key." },
    { IT_BOOL,   "Stick switches weapons", "StickWeaponSwitch", 0, &g_cfg.stickWeaponSwitch, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0,
      "Right stick up/down: next / previous weapon. Off = take guns from your holsters (or the weapon spawner) instead. The sniper scope's zoom stays on the stick." },
    { IT_BOOL,   "Left-handed",            "LeftHanded", 0, &g_cfg.leftHanded, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, "Gun in the left hand." },
    { IT_BOOL,   "Two-handed bracing",     "TwoHanded", 0, &g_cfg.twoHanded, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0,
      "Hold the other grip near the gun to aim with both hands." },
    { IT_FLOAT,  "Two-handed reach",       "TwoHandReach", &g_cfg.twoHandReach, 0, 0, 10, 50, 400, "%.0f %%", 1, 0, 0, 0, 0,
      "How far from the gun your other hand can squeeze its grip and still take hold of it - and how far it can then stray before it lets go. 100% is as before v155; more grabs it from further away (and from further under the DC-17m)." },
    { IT_BOOL,   "Two-handed: keep hold", "TwoHandKeep", 0, &g_cfg.twoHandKeep, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0,
      "On: once your other hand has the gun, it keeps it until you let go of that grip, however far your hand strays (the gun points from your gun hand towards it). Off: it lets go if your hand strays too far from the gun (see Two-handed reach)." },
    { IT_FLOAT,  "Aim pitch",              "AimPitch", &g_cfg.aimPitch, 0, 0, 1, -45, 45, "%.0f deg", 1, 0, 0, 0, 0,
      "Tilts every gun's barrel - and your aim with it - relative to the controller. To turn one gun in your hand: 'Calibrate held gun'." },
    { IT_BOOL,   "Holsters",               "Holsters", 0, &g_cfg.holsters, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0,
      "Guns live on your body: pistol on your hip, DC-17m over your shoulder, a picked-up weapon over the other shoulder. Squeeze the gun hand's grip there to take one; let go and it goes back." },
    { IT_BOOL,   "Hip revive tool",        "ReviveHolster", 0, &g_cfg.reviveHolster, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0,
      "The bacta revive tool hangs on the back of your gun-hand hip. Reach back with an empty gun hand and squeeze grip to hold it, aim at a downed squadmate and hold right trigger to revive." },
    { IT_BOOL,   "Shoulder grip cycles weapon", "ShoulderGripCycle", 0, &g_cfg.shoulderGripCycle, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0,
      "Reach over your gun-hand shoulder and hold grip (~1.5 s) to cycle to the next carried weapon or DC-17m mode (fallback if physical attachment swaps fail)." },
    { IT_CHOICE, "Gun grip",               "GripMode", 0, 0, &g_cfg.gripMode, 0, 0, 0, 0, 1, kGripNames, kGripVals, 2, 0,
      "Holsters: keep squeezing to hold the gun, or squeeze once to take it and again to put it back." },
    { IT_BOOL,   "Fast weapon swap",       "FastWeaponSwap", 0, &g_cfg.fastSwap, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0,
      "Holsters: the gun is ready the moment you grab it (skips the game's put-away and draw animations)." },
    { IT_BOOL,   "Picked-up gun to your hand", "PickupToHand", 0, &g_cfg.pickupToHand, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0,
      "Holsters: a gun you pick up (point at it, X) comes straight into your gun hand, in place of the gun there. An empty hand gets it too: in hold mode it stays in that hand until you squeeze the grip. Let go of it and it goes onto your back, over your other shoulder. Off: it goes onto your back at once (a clack, and a tick in both hands), as before v161." },
    { IT_BOOL,   "Back gun: either hand",  "BackGunEitherHand", 0, &g_cfg.backEitherHand, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0,
      "Holsters: the gun on your back (the one you picked up) also comes out when your other hand reaches over its own shoulder and squeezes. It lands in your gun hand, in place of the gun there; that hand's grip keeps it. Off: only the gun hand takes it, reaching across." },
    { IT_BOOL,   "Physical attachments",   "PhysicalAttachments", 0, &g_cfg.physicalAttachments, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0,
      "DC-17m (with Holsters): the sniper and anti-armour modules hang on your chest. Take one with your free hand, line it up along the gun and push it on until it locks. To take one off, squeeze your free hand's grip on it. Let go of a module and it floats back to your chest." },
    { IT_BOOL,   "Blaster barrel attachment", "BlasterBarrelModule", 0, &g_cfg.blasterBarrel, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0,
      "Physical attachments: the blaster barrel is an attachment too. Off the gun it hangs high on your chest on your free-hand side, above the anti-armour module, and the bare DC-17 core won't fire until the barrel or a module is on it. To take it off, grab it on top and pull your hand away. Off: the gun is the blaster whenever no module is on it." },
    { IT_BOOL,   "Place attachments",      0, 0, &g_cfg.placeModules, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0,
      "Physical attachments: while this is on, an attachment you let go of hangs right where you let go of it, from then on (saved). Take one from your chest or off the gun, hold it where you want it on your body and let go. A double tick says it's placed. Turn this off again when you're done." },
    { IT_ACTION, "Reset attachment spots", 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, Motion_ResetModuleSpots,
      "Every attachment back to where it hangs by default." },
    { IT_BOOL,   "Physical grenades",      "PhysicalGrenades", 0, &g_cfg.physicalGrenades, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0,
      "Grenades hang on your chest on the gun-hand side, one spot per type. Take one with an empty hand, pull that hand's trigger to arm it, and let go to throw it. Let go unarmed and it goes back." },
    { IT_FLOAT,  "Grenade throw strength", "GrenadeThrowStrength", &g_cfg.grenadeThrowScale, 0, 0, 0.25f, 0.5f, 5.0f, "%.2f x", 1, 0, 0, 0, 0,
      "Physical grenades: how fast they fly, times your hand's own speed. 2 to start. Higher throws farther with less effort." },
    { IT_BOOL,   "Cook grenades",          "GrenadeCook", 0, &g_cfg.grenadeCook, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0,
      "Physical grenades: the fuse starts when you arm it, not when you throw it. Hold it too long and it goes off in your hand." },
    { IT_BOOL,   "Grab scavenger droids",  "ScavGrab", 0, &g_cfg.scavGrab, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0,
      "A scavenger droid that latches onto your face shows on your visor. Reach up and squeeze a grip on it to tear it off, then stab it, shoot it, or throw it (it blows up where it lands)." },
    { IT_BOOL,   "Scavenger close-up",     "ScavCloseUp", 0, &g_cfg.scavDrillView, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0,
      "A droid on your face is shown the way the game shows it: clamped over your visor, its arms hooked over your helmet and its drill spinning at the glass, with the game's own animation and sounds. Off: the whole droid, digging at your visor." },
    { IT_BOOL,   "Scavenger droids dig",   "ScavDigging", 0, &g_cfg.scavDig, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0,
      "A droid on your face attacks your visor: it rears back, slams its head into the glass and grinds there, quicker and harder as its drill gets going, and turns on a hand that reaches for it. Each blow thuds in the controllers. Off: it just clings there." },
    { IT_BOOL,   "Sniper scope",           "SniperScope", 0, &g_cfg.scope, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0,
      "DC-17m sniper: bring the scope up to your eye for a live magnified view through it, in the game's own scope style. Right stick up/down changes the zoom while you look through it." },
    { IT_FLOAT,  "Scope field of view",    "ScopeField", &g_cfg.scopeField, 0, 0, 1, 12, 32, "%.0f deg", 1, 0, 0, 0, 0,
      "How wide the clear circle looks through the eyepiece. Smaller shows more of the scope's ring and markings." },
    { IT_BOOL,   "Animated elite beam",    "AnimatedEliteBeam", 0, &g_cfg.animatedGuns, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0,
      "Geonosian elite beam: hold its detailed first-person model, animated as in the game. The needles twitch and the barrel spins up as you charge and fire. Off = the plain third-person model." },
    { IT_BOOL,   "Dual pistols",           "DualPistols", 0, &g_cfg.dualPistols, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0,
      "With the DC-15s out, a second one in your left hand: left trigger fires it. No grenades while dual wielding." },
    { IT_BOOL,   "Physical reloading",     "PhysicalReload", 0, &g_cfg.physicalReload, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0,
      "Squeeze your free hand's grip at your chest for a new cell, round, magazine or shell and push it into the gun; B ejects or opens it. SMG: push its latch shut after. Shotgun: shells go in its side window; pump every shot with a brisk tug on its handle. Concussion rifle: bring the cell to its seat, then push the barrel back up. Bowcaster: lay the bar in on top." },
    { IT_BOOL,   "DC-17m charging handle reload", "BlasterChargingHandle", 0, &g_cfg.blasterChargingHandle, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0,
      "On the DC-17m blaster, emptying the magazine locks the left-side charging handle forward. After inserting a fresh power cell, grab the charging handle with your free hand's grip and pull it back to chamber and fire." },
    { IT_BOOL,   "Shotgun: lock the pump", "ShotgunPumpLock", 0, &g_cfg.sgPumpLock, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0,
      "Physical reloading. On: with a live shell in the chamber the shotgun's pump stays locked until you fire, so you can't throw a good shell out by accident. Off (the default): a firm pull works it anyway, and the shell comes out." },
    { IT_BOOL,   "Ammo first when reloading", "ReloadFirst", 0, &g_cfg.reloadFirst, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0,
      "While the gun in your hand needs reloading (its cell, magazine, round, bar or drum out or empty; the shotgun rolled open or empty) and you have more, your free hand's squeeze at your chest always takes a new one, even on a grenade. Off = the grenade under your hand comes first." },
    { IT_BOOL,   "Bowcaster charged shot", "BowcasterChargedShot", 0, &g_cfg.bcChargedShot, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0,
      "Hold the trigger about a second to charge the bowcaster's skewer bolt (three of its shots), then let go to fire it. A quick pull fires a normal bolt. Off = as in the game, where it only charges zoomed in." },
    { IT_CHOICE, "Rocket launcher spare drums", "RocketSpareDrums", 0, 0, &g_cfg.rlSpareDrums, 0, 0, 0, 0, 1, kDrumNames, kDrumVals, 5, 0,
      "Full drums of 5 rockets the Wookiee rocket launcher holds besides the one in it. None = as in the game: its 5 rockets are all it holds, and another launcher you pick up only fills it back up. A launcher you find comes with its spare drums; the weapon spawner fills them too. Fewer never takes away rockets you carry." },
    { IT_BOOL,   "Ammo counter on the gun", "AmmoCounter", 0, &g_cfg.ammoCounter, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, "The weapon's own ammo display, on the gun in your hand." },
    { IT_BOOL,   "Turrets in VR",          "Turrets", 0, &g_cfg.turrets, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0,
      "On a turret you stay where you got on, and the gun itself is in front of you. Squeeze a grip on it, anywhere, to take hold: it turns to follow your hands, at its own speed and within its limits. Either trigger fires (the left one while that hand holds it). While you hold it, the right stick turns you round the turret, gun and all. Use (X) gets off. Off = as before." },
    { IT_FLOAT,  "Turret turning speed",   "TurretSpeed", &g_cfg.turretSpeed, 0, 0, 0.25f, 0.25f, 4.0f, "%.2f x", 1, 0, 0, 0, 0,
      "How fast a turret can follow your hands, times the game's own speed (55 degrees a second for most). Lower feels heavier, higher keeps up with quick swings." },
    { IT_BOOL,   "Full body on turrets",   "TurretBody", 0, &g_cfg.turretBody, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0,
      "Your full body drawn while you stand at a turret. Off (the default): only your gloves, on the gun's handles, so nothing of the body gets in the way of the gun or your view. At the guns you sit at it's never drawn." },
    { IT_BOOL,   "Inside the gunship's ball turret", "GunshipBall", 0, &g_cfg.gunshipBall, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0,
      "On the gunship's ball turret you sit inside the ball: its frame and glass round you, the gun's grips in front of you, and you see out over the gun. The ball turns round you as you aim, and you feel its motor in your hands while it turns. Off = the ball hidden and your eyes at the game's eye, as the game's own view has it." },
    { IT_BOOL,   "AT-TE cannon in first person", "AtteFirstPerson", 0, &g_cfg.atteFirstPerson, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0,
      "The AT-TE's huge cannon as the game has it: its own first-person view, the cannon in front of you with the gunner's arms on its levers, and it turns to where you aim (at its own speed). Either trigger fires, Use gets off. Off = shown and taken in your hands like the other turrets." },
    { IT_CHOICE, "AT-TE cannon aim",       "AtteAim", 0, 0, &g_cfg.atteAim, 0, 0, 0, 0, 1, kAtteAimNames, kAtteAimVals, 2, 0,
      "What the AT-TE's cannon follows in first person. Your head: it turns to where you look, as the game's view does. Your gun hand: it turns to where your gun hand points, and you can look about freely." },
    { IT_FLOAT,  "AT-TE view height",      "AtteViewHeight", &g_cfg.atteViewUp, 0, 0, 0.05f, -0.3f, 0.6f, "%+.2f m", 1, 0, 0, 0, 0,
      "In the AT-TE cannon's first-person view: your eyes this far over the game's eye. Higher puts the cannon lower in your view, so you see more over it to where you aim; lower brings it up. Changes at once, even while you're on it." },
    { IT_BOOL,   "Physical melee",         "PhysicalMelee", 0, &g_cfg.physicalMelee, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, "Punch or slash with your free hand to strike with the wrist knife." },
    { IT_FLOAT,  "Melee swing speed",      "MeleeSpeed", &g_cfg.meleeSpeed, 0, 0, 0.1f, 1.2f, 4.0f, "%.1f m/s", 1, 0, 0, 0, 0, "How hard you must swing. Lower = easier, higher = fewer accidental strikes." },
    { IT_BOOL,   "Gun-hand bash",          "MeleeGunBash", 0, &g_cfg.meleeGunBash, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, "A hard swing of the gun hand also strikes." },
    { IT_BOOL,   "Melee needs a fist",     "MeleeNeedsFist", 0, &g_cfg.meleeNeedsFist, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, "Only strike while squeezing the free hand's grip." },
    { IT_BOOL,   "Melee aim assist",       "MeleeAssist", 0, &g_cfg.meleeAssist, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, "Strikes land on the enemy nearest your swing." },
    { IT_BOOL,   "Vibration",              "Haptics", 0, &g_cfg.haptics, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0,
      "The controllers vibrate: as you fire, and with the four below. Off = no vibration at all." },
    { IT_BOOL,   "Vibration: jump and land", "HapticJump", 0, &g_cfg.hapticJump, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0,
      "A kick in both hands as you jump, and a thud as you land - harder the further you fell." },
    { IT_BOOL,   "Vibration: your hits",   "HapticHits", 0, &g_cfg.hapticHits, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0,
      "A tick in your gun hand when your shot (or grenade) hits an enemy, and two when it kills." },
    { IT_BOOL,   "Vibration: explosions",  "HapticExplosions", 0, &g_cfg.hapticExplosions, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0,
      "Explosions near you shake both hands - harder and longer the nearer they are. Big ones are felt from further away." },
    { IT_BOOL,   "Vibration: footsteps",   "HapticFootsteps", 0, &g_cfg.hapticFootsteps, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0,
      "A light tap at each step as you move, one hand then the other - harder when you run." },
    { IT_FLOAT,  "Extra vibration strength", "HapticStrength", &g_cfg.hapticStrength, 0, 0, 0.1f, 0.2f, 2.0f, "%.1f x", 1, 0, 0, 0, 0,
      "How strong the jump, hit, explosion and footstep vibrations are (firing's stays as it is)." },
    { IT_BOOL,   "Hold third-person gun model", "ThirdPersonWeapon", 0, &g_cfg.thirdPersonWeapon, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0,
      "Off = the game's first-person arms + gun." },
    { IT_FLOAT,  "Held gun size",          0, 0, 0, 0, 0.02f, 0.1f, 4.0f, "%.2f x", 1, 0, 0, 0, 0,
      "The size of just the gun you're holding (saved for that gun), against the game's own size for it; Gun size (every gun) goes on top. 'Reset held gun to defaults' gives it back its own.", Motion_HeldWeaponScale },
    { IT_ACTION, "Calibrate held gun (F12)", 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, ActCalibrate,
      "Closes the menu. Sticks and buttons move and turn the gun in your hand - your aim turns with it. Hold the RIGHT STICK IN for a second to save and finish (or F12). A card beside you lists the controls. 'Reset held gun to defaults' undoes it. (Left-handed: the left stick.)" },
    { IT_BOOL,   "Aim follows the gun's angle", "AimFollowsGun", 0, &g_cfg.aimFollowsGun, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0,
      "On: a gun you've turned in your hand with 'Calibrate held gun' shoots where its barrel points - shots, crosshair and scope. Off: they follow the controller, however the gun is turned (as before v150)." },
    { IT_BOOL,   "Shots straight down the barrel", "ShotsDownBarrel", 0, &g_cfg.shotsDownBarrel, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0,
      "On: your gun's shots fly straight down its barrel, to where the crosshair is. The game aims each one at what a line from your eye (beside the barrel, parallel to it) hits: a little off the barrel - more the nearer you aim. Off: as the game aims them." },
    { IT_BOOL,   "Bolts at full speed",    "BoltFullSpeed", 0, &g_cfg.boltFullSpeed, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0,
      "The game's laser bolts start from rest and are sped up to their full 6000-7000 units/s over a tenth of a second - as you strafe you outpace them sideways, so they seem to come from beside you. On: each one is sent off at its full speed. Off: as the game has them." },
    { IT_BOOL,   "Bolts drawn from your gun", "BoltFromGun", 0, &g_cfg.boltFromGun, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0,
      "A bolt doesn't take your speed: as you strafe it's left behind, so it looked to come from beside your gun. On: as you move, each bolt is drawn leaving the gun you hold and eases onto its own path over its first few metres - only how it's drawn: where it flies and what it hits stay the game's. Off: drawn where it is." },
    { IT_FLOAT,  "Bolts out of the barrel", "BoltHide", &g_cfg.boltHide, 0, 0, 10, 0, 300, "%.0f %%", 1, 0, 0, 0, 0,
      "Your bolts' long streak showed behind the gun the moment you fired. Each stays hidden until it's this far out of the muzzle - 100% is as far as its streak reaches back, so it starts at the barrel. Raise it if a tail still shows behind the gun, lower it if bolts appear too far out; 0 = off." },

    { IT_ACTION, "Reset held gun to defaults", 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, Motion_ResetHeldWeapon,
      "Forgets the saved position/rotation/size of the gun in your hand." },

    { IT_FLOAT,  "Support hand height on gun", "SupportHandUp", &g_cfg.supportUp, 0, 0, 0.005f, -0.15f, 0.15f, "%+.1f cm", 100, 0, 0, 0, 0,
      "Where your other hand sits on the gun when you grab it (squeeze grip near the front of the gun)." },
    { IT_FLOAT,  "Support hand left / right",  "SupportHandSide", &g_cfg.supportSide, 0, 0, 0.005f, -0.15f, 0.15f, "%+.1f cm", 100, 0, 0, 0, 0, 0 },
    { IT_FLOAT,  "Gun size (every gun)",   "GunSize", &g_cfg.gunSize, 0, 0, 0.05f, 0.5f, 2.0f, "%.2f x", 1, 0, 0, 0, 0,
      "Every gun in your hands and on your holsters, this many times its own size (1.00: the size the game draws it in the commando's hand). 'Held gun size' sets the size of just the gun you're holding, on top of this." },

    { IT_HEADER, "HANDS" },
    { IT_BOOL,   "Full body (experimental)", "ShowBody", 0, &g_cfg.showBody, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0,
      "Experimental, off to start: your whole commando under you, legs that step and bend as you crouch, its arms reaching your hands. Head hidden. It doesn't always keep up when you move around a lot. Crouch for real and your real height work without it." },
    { IT_CHOICE, "Full body's hands",       "BodyHands", 0, 0, &g_cfg.bodyHands, 0, 0, 0, 0, 1, kBodyHandNames, kBodyHandVals, 3, 0,
      "Its own: the body's own hands, posed to yours - fingers from your controllers, the game's own grip round each gun. They're the commando's size, a quarter to a third bigger than your real hand, so 'guns fit' draws the guns at the size that fits them (as the game draws the commando's); 'guns as now' keeps the guns your real hand's size. Gloves: as before - your gloves, its hands hidden inside them (gloves off: its hands just turn with yours)." },
    { IT_CHOICE, "Full body's arms reach",  "BodyArmStretch", 0, 0, &g_cfg.bodyArmStretch, 0, 0, 0, 0, 1, kStretchNames, kStretchVals, 3, 0,
      "Its own hands (or the gloves off): when your hand is further out than the commando's arm reaches (its shoulders sit a little wider and higher than yours), the arm is made longer to get there, so its hand stays on the gun and on its arm. It's never made longer than this; further out than that, the arm points at your hand and its hand is short of it. Own length: never longer." },
    { IT_CHOICE, "Full body's shoulder pads", "BodyShoulderPads", 0, 0, &g_cfg.bodyPads, 0, 0, 0, 0, 1, kPadNames, kPadVals, 3, 0,
      "The commando's shoulder pads sit high, just below your eyes, and holding a gun in both hands swings one in front of your face. Out of your face: they sit a little lower, further out and further back, so they stay at the bottom edge of your view and are never hidden. As the commando has them: where the game's model has them. Hidden: not drawn." },
    { IT_ACTION, "Calibrate body (T-pose)", 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, ActBodyCal,
      "Stand up straight, arms straight out to your sides like a T, and hold still for a second: the body takes your arm length, and you see from your own height." },
    { IT_BOOL,   "See from my real height", "RealHeight", 0, &g_cfg.realHeight, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0,
      "After the T-pose: your eyes at your own height above the floor, whatever height you recentred at (crouching for real goes by it too). Play standing; seated, turn it off. Off = the game's eye height." },
    { IT_CHOICE, "Body armour",             "BodySkin", 0, 0, &g_cfg.bodySkin, 0, 0, 0, 0, 1, kSkinNames, kSkinVals, 6, 0,
      "Whose armour your body wears: Boss (RC-1138) - you - or one of your squad, plain white, or whatever the game gave your own body." },
    { IT_FLOAT,  "Body: neck behind eyes",  "BodyBack", &g_cfg.bodyBack, 0, 0, 0.01f, -0.10f, 0.30f, "%.0f cm", 100, 0, 0, 0, 0, "More if you see into the body's collar when you look down." },
    { IT_FLOAT,  "Body: neck below eyes",   "NeckDrop", &g_cfg.neckDrop, 0, 0, 0.01f, 0.05f, 0.40f, "%.0f cm", 100, 0, 0, 0, 0, "More = shoulders lower, further out of view." },
    { IT_BOOL,   "Crouch for real",         "PhysicalCrouch", 0, &g_cfg.physicalCrouch, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0,
      "Crouch or kneel in your room and the game crouches too (you still see from your own height)." },
    { IT_FLOAT,  "Crouch depth",            "CrouchDepth", &g_cfg.crouchDepth, 0, 0, 0.02f, 0.20f, 0.80f, "%.0f cm", 100, 0, 0, 0, 0, "How far below where you recentred your head goes before the game crouches." },
    { IT_BOOL,   "Action animations",      "ActionAnimations", 0, &g_cfg.actionAnims, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0,
      "The game's first-person arms when you give a squad order, hack a panel, set a charge or a mine, or use a bacta dispenser. Off (the default): hidden - your own hands and body stay and nothing floats in front of you. On: the game's animation plays in front of you, as on a flat screen." },
    { IT_BOOL,   "Squad orders by hand signal", "HandSignals", 0, &g_cfg.handSignals, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0,
      "Hold Y on your free hand, sign with that hand and let go of Y. Two pushes forward: Search & Destroy. Hand up by your face, then down: Form Up. A level circle, like a lasso: Recall. Y tapped twice: Secure Position, where your gun points. Hold Y + free-hand grip and point at a squad command position (sniper, slice, demo, breach, turret...) then release to initiate it. Hold Y and press B: pause menu. Off: Y is the pause menu, as before." },
    { IT_ACTION, "Hand signal settings...", 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, ActSignPage,
      "How big and how fast each hand signal has to be, if some of yours aren't recognised." },
    { IT_BOOL,   "Orders keep your gun",   "OrderKeepsGun", 0, &g_cfg.orderKeepsGun, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0,
      "Squad orders (hand signals, sticks, X on a squad marker) without the game's own hand-signal animation, which puts your gun away for a second and a half (and isn't drawn in VR anyway). Off, or with Action animations on: as the game does it." },
    { IT_BOOL,   "Show gloves",            "Hands", 0, &g_cfg.hands, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0 },
    { IT_BOOL,   "Commando gloves (game model)", "CommandoGloves", 0, &g_cfg.commandoGloves, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, "The game's own textured commando gloves. Off = simple built-in gloves." },
    { IT_BOOL,   "Gun hand wraps the gun", "GunGripHand", 0, &g_cfg.gunGripHand, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, "Gun hand uses the game's grip pose round the gun." },
    { IT_FLOAT,  "Gun hand forward/back",  "HandGunFwd",  &g_cfg.hgFwd,  0, 0, 0.005f, -0.15f, 0.15f, "%.3f m", 1, 0, 0, 0, 0, 0 },
    { IT_FLOAT,  "Gun hand up/down",       "HandGunUp",   &g_cfg.hgUp,   0, 0, 0.005f, -0.15f, 0.15f, "%.3f m", 1, 0, 0, 0, 0, 0 },
    { IT_FLOAT,  "Gun hand left/right",    "HandGunSide", &g_cfg.hgSide, 0, 0, 0.005f, -0.15f, 0.15f, "%.3f m", 1, 0, 0, 0, 0, 0 },
    { IT_FLOAT,  "Glove size",             "HandScale", &g_cfg.handScale, 0, 0, 0.02f, 0.5f, 1.6f, "%.2f x", 1, 0, 0, 0, 0, 0 },
    { IT_FLOAT,  "Glove forward / back",   "HandOffsetForward", &g_cfg.handOffsetFwd, 0, 0, 0.005f, -0.15f, 0.15f, "%+.1f cm", 100, 0, 0, 0, 0, 0 },
    { IT_FLOAT,  "Glove up / down",        "HandOffsetUp", &g_cfg.handOffsetUp, 0, 0, 0.005f, -0.15f, 0.15f, "%+.1f cm", 100, 0, 0, 0, 0, 0 },
    { IT_FLOAT,  "Glove in / out",         "HandOffsetOut", &g_cfg.handOffsetOut, 0, 0, 0.005f, -0.15f, 0.15f, "%+.1f cm", 100, 0, 0, 0, 0, 0 },
    { IT_FLOAT,  "Glove tilt (pitch)",     "HandPitch", &g_cfg.handPitch, 0, 0, 5, -180, 180, "%+.0f deg", 1, 0, 0, 0, 0, 0 },
    { IT_FLOAT,  "Glove turn (yaw)",       "HandYaw", &g_cfg.handYaw, 0, 0, 5, -180, 180, "%+.0f deg", 1, 0, 0, 0, 0, 0 },
    { IT_FLOAT,  "Glove roll",             "HandRoll", &g_cfg.handRoll, 0, 0, 5, -180, 180, "%+.0f deg", 1, 0, 0, 0, 0, 0 },

    { IT_HEADER, "" },
    { IT_ACTION, "Close menu", 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, ActClose, "Numpad +, B, or holding the right stick in also closes it." },
};
static const int kNumItems = sizeof(g_items) / sizeof(g_items[0]);

// ------------------------------------------------------------------ the weapon spawner page (- key)
// Entries in Motion_SpawnRequest's order (motion.cpp kSpawn): guns, grenades, refill all ammo, turrets.
static void ActSettingsPage();
template <int N> static void ActSpawn();
#define SPAWN(n, label, help) { IT_ACTION, label, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, ActSpawn<n>, help, 0, n + 1 }
static const char kGunHelp[] = "Given to you with full ammo and put straight into your hand (the menu closes). A Trandoshan, Wookiee or "
                               "Geonosian gun takes the place of the one you carry, which drops at your feet - as when you pick one up.";
static const char kGrenHelp[] = "Given to you, or topped up to the most you can carry. Take them from your chest as usual.";
static const char kTurHelp[] = "Put down in front of you, facing the way you look, with you on it at once (the menu closes). The use button "
                               "gets you off, back where you stood. One at a time: another takes the last one away. It needs some open "
                               "floor - if there's no room near you, it says so.";
static Item g_wItems[] = {
    { IT_HEADER, "REPUBLIC" },
    SPAWN(0,  "DC-15s pistol",                  kGunHelp),
    SPAWN(1,  "DC-17m blaster",                 kGunHelp),
    SPAWN(2,  "DC-17m sniper attachment",       kGunHelp),
    SPAWN(3,  "DC-17m anti-armour attachment",  kGunHelp),
    { IT_HEADER, "TRANDOSHAN" },
    SPAWN(4,  "Shotgun",                        kGunHelp),
    SPAWN(5,  "SMG",                            kGunHelp),
    SPAWN(6,  "LS-150 heavy repeater",          kGunHelp),
    SPAWN(7,  "Concussion rifle",               kGunHelp),
    { IT_HEADER, "WOOKIEE AND GEONOSIAN" },
    SPAWN(8,  "Bowcaster",                      kGunHelp),
    SPAWN(9,  "Rocket launcher",                kGunHelp),
    SPAWN(10, "Geonosian elite beam",           kGunHelp),
    { IT_HEADER, "GRENADES" },
    SPAWN(11, "Thermal detonators",             kGrenHelp),
    SPAWN(12, "Sonic detonators",               kGrenHelp),
    SPAWN(13, "Flash-bangs",                    kGrenHelp),
    SPAWN(14, "EMP grenades",                   kGrenHelp),
    { IT_HEADER, "AMMO" },
    SPAWN(15, "Refill all ammo",                "Every weapon and grenade you carry, filled to the most it can hold."),
    { IT_HEADER, "TURRETS - try one anywhere" },
    SPAWN(16, "E-Web repeating blaster",        kTurHelp),
    SPAWN(17, "Geonosian sonic cannon",         kTurHelp),
    SPAWN(18, "Gunship ball turret (beam)",     kTurHelp),
    SPAWN(19, "Trandoshan missile turret",      kTurHelp),
    SPAWN(20, "Wookiee cannon (rail)",          "Put down in front of you with you on it at once (the menu closes); the use button gets you off, back where "
                                                "you stood. Its rail runs it along an arc in front of it with the left stick - kept to the stretch that's clear."),
    SPAWN(21, "Wookiee heavy turret",           kTurHelp),
    SPAWN(22, "AT-TE cannon (huge - outdoors)", "The walker's own cannon - without the walker under it, so you sit up where its top would be. "
                                                "Needs a lot of open space and sky: it says if there's no room."),
    { IT_HEADER, "" },
    { IT_ACTION, "RCVR settings", 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, ActSettingsPage, "Back to the settings (numpad + opens them too)." },
    { IT_ACTION, "Close", 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, ActClose, "The - key or B also closes it." },
};
#undef SPAWN
// ------------------------------------------------------------------ the hand signals' page (from HANDS)
static Item g_sItems[] = {
    { IT_HEADER, "SQUAD ORDERS BY HAND SIGNAL" },
    { IT_BOOL,   "Squad orders by hand signal", "HandSignals", 0, &g_cfg.handSignals, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0,
      "Hold Y on your free hand, sign with that hand and let go of Y. Two pushes forward: Search & Destroy. Hand up by your face, then down: Form Up. A level circle, like a lasso: Recall. Y tapped twice: Secure Position, where your gun points. Hold Y + free-hand grip and point at a squad command position (sniper, slice, demo, breach, turret...) then release to initiate it. Hold Y and press B: pause menu. Off: Y is the pause menu, as before." },
    { IT_FLOAT,  "Push speed",        "SignPushSpeed", &g_cfg.signPushSpeed, 0, 0, 0.1f, 0.3f, 3.0f, "%.1f m/s", 1, 0, 0, 0, 0,
      "Search & Destroy: how fast each of the two pushes forward has to be. Lower it if your pushes aren't seen (rcvr.log: 'Hand signal')." },
    { IT_FLOAT,  "Push distance",     "SignPushCm", &g_cfg.signPushCm, 0, 0, 1.0f, 2.0f, 30.0f, "%.0f cm", 1, 0, 0, 0, 0,
      "Search & Destroy: how far forward each push has to go." },
    { IT_FLOAT,  "Form Up: lowering",  "SignDropCm", &g_cfg.signDropCm, 0, 0, 1.0f, 6.0f, 60.0f, "%.0f cm", 1, 0, 0, 0, 0,
      "Form Up: how far the hand has to come down." },
    { IT_FLOAT,  "Form Up: start height", "SignHighCm", &g_cfg.signHighCm, 0, 0, 1.0f, -10.0f, 60.0f, "%.0f cm below eyes", 1, 0, 0, 0, 0,
      "Form Up: the hand has to start no lower than this below your eyes. More = it can start lower." },
    { IT_FLOAT,  "Recall: circle",     "SignCircleDeg", &g_cfg.signCircleDeg, 0, 0, 15.0f, 150.0f, 540.0f, "%.0f deg", 1, 0, 0, 0, 0,
      "Recall: how far round its middle the hand has to go in a level circle, like a lasso (360 = once round), either way." },
    { IT_FLOAT,  "Secure Position: double tap",        "SignDoubleTapSec", &g_cfg.signDoubleTapSec, 0, 0, 0.05f, 0.2f, 0.8f, "%.2f s", 1, 0, 0, 0, 0,
      "Secure Position: the second tap of Y has to come within this long of the first." },
    { IT_HEADER, "" },
    { IT_ACTION, "Back to the settings", 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, ActSettingsPage, "The other RCVR settings (B too)." },
};
static const int kNumSItems = sizeof(g_sItems) / sizeof(g_sItems[0]);
static const int kNumWItems = sizeof(g_wItems) / sizeof(g_wItems[0]);
static char g_spawnStat[32][32];          // what you have of each entry (refreshed with the page)
static bool g_spawnPlayer = false;        // in a mission, with a commando to give things to

// ------------------------------------------------------------------ state
static bool g_open = false, g_dirty = true;
static int  g_sel = 1, g_scroll = 0;
static int  g_page = 0;                   // 0 settings, 1 weapon spawner, 2 body calibration (T-pose), 3 the hand signals
static Item* g_list = g_items;            // the page's items
static int  g_count = kNumItems;
static int  g_pageSel[4] = { 1, 1, 1, 1 }, g_pageScroll[4] = { 0, 0, 0, 0 };
static vr::VROverlayHandle_t g_menuOvl = vr::k_ulOverlayHandleInvalid;
static ID3D11Texture2D* g_menuTex = nullptr;
static HDC     g_dc = nullptr;
static HBITMAP g_bmp = nullptr;
static uint32_t* g_bits = nullptr;
static HFONT   g_fTitle = nullptr, g_fItem = nullptr, g_fSmall = nullptr, g_fHelp = nullptr;
static const int W = 1000, H = 1150, ROWH = 46, TOP = 96, HELPH = 186, ROWS = (H - TOP - HELPH - 10) / ROWH;   // (HELPH: the help
                                                                                                                 //  box at the bottom)
static bool g_warnedInit = false;
static bool g_card = false;               // (v164) the gun calibration's controls are showing on the menu's panel, the menu closed
static const float kMenuWidth = 0.9f, kCardWidth = 0.6f;   // (metres)

static bool Init()
{
    static bool failed = false;                             // (its picture couldn't be made: no menu, rather than a crash
    if (g_menuOvl != vr::k_ulOverlayHandleInvalid) return !failed;   //  drawing into one that isn't there)
    vr::IVROverlay* ovl = VR_OverlayIface();
    ID3D11Device* d = VR_D3D11Device();
    if (!ovl || !d) { if (!g_warnedInit) { g_warnedInit = true; Log("Menu: SteamVR overlay not available"); } return false; }
    if (ovl->CreateOverlay("rcvr.menu", "RCVR settings", &g_menuOvl) != vr::VROverlayError_None) {
        g_menuOvl = vr::k_ulOverlayHandleInvalid; Log("Menu: could not create the overlay"); return false;
    }
    ovl->SetOverlayWidthInMeters(g_menuOvl, kMenuWidth);
    ovl->SetOverlaySortOrder(g_menuOvl, 100);

    D3D11_TEXTURE2D_DESC td = {};
    td.Width = W; td.Height = H; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(d->CreateTexture2D(&td, nullptr, &g_menuTex))) { failed = true; Log("Menu: texture creation failed"); return false; }

    BITMAPINFO bi = {};
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader); bi.bmiHeader.biWidth = W; bi.bmiHeader.biHeight = -H;   // top-down
    bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
    g_dc = CreateCompatibleDC(nullptr);
    g_bmp = CreateDIBSection(g_dc, &bi, DIB_RGB_COLORS, (void**)&g_bits, nullptr, 0);
    if (!g_dc || !g_bmp || !g_bits) { failed = true; Log("Menu: its picture couldn't be made (no memory)"); return false; }
    SelectObject(g_dc, g_bmp);
    auto font = [](int h, int w) { return CreateFontA(-h, 0, 0, 0, w, 0, 0, 0, ANSI_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, "Segoe UI"); };
    g_fTitle = font(44, FW_BOLD); g_fItem = font(30, FW_NORMAL); g_fSmall = font(24, FW_NORMAL); g_fHelp = font(20, FW_NORMAL);
    SetBkMode(g_dc, TRANSPARENT);
    Log("Menu ready (numpad + or the right stick held in opens it; the - key opens its weapon spawner)");
    return true;
}

// ------------------------------------------------------------------ values
static float* FloatPtr(const Item& it, const char** name = nullptr)
{
    if (it.dynF) return it.dynF(name);
    return it.f;
}

static void ValueText(const Item& it, char* out, int n)
{
    out[0] = 0;
    switch (it.type) {
    case IT_FLOAT: {
        const char* wn = nullptr;
        float* p = FloatPtr(it, &wn);
        if (!p) { snprintf(out, n, "(no gun)"); break; }
        snprintf(out, n, it.fmt, *p * it.show);
        unsigned w = 0, h = 0;                                   // (the picture's size it comes to - and whether it's in use)
        int st = 0;
        if (p == &g_cfg.renderScale && RCVR_RenderSizeNow(&w, &h, &st)) {
            size_t l = strlen(out);
            if (st == 0) snprintf(out + l, n - (int)l, "  %ux%u now", w, h);
            else if (RCVR_RenderSize(*p, &w, &h)) snprintf(out + l, n - (int)l, st == 1 ? "  %ux%u soon" : "  %ux%u next start", w, h);
        } else if (p == &g_cfg.renderScale && RCVR_RenderSize(*p, &w, &h)) { size_t l = strlen(out); snprintf(out + l, n - (int)l, "  (%ux%u)", w, h); }
        break;
    }
    case IT_BOOL:   snprintf(out, n, "%s", *it.b ? "ON" : "OFF"); break;
    case IT_CHOICE:
        for (int k = 0; k < it.nChoices; ++k) if (*it.i == it.values[k]) { snprintf(out, n, "%s", it.choices[k]); break; }
        break;
    case IT_ACTION:
        if (it.action == ActTracking) { bool* t = VR_TrackingFlag(); snprintf(out, n, "%s", t && *t ? "ON" : "OFF"); }
        else if (it.action == ActCalibrate) { if (!Motion_CanCalibrate()) snprintf(out, n, "in a mission"); }
        else if (it.action == ActBodyCal) {
            if (g_cfg.bodyCalSpan > 0.5f) snprintf(out, n, g_cfg.bodyCalEye > 0.5f ? "%.2f m / %.2f m" : "%.2f m", g_cfg.bodyCalSpan, g_cfg.bodyCalEye);
            else snprintf(out, n, "not yet");
        }
        else if (it.spawn > 0 && it.spawn <= 32) snprintf(out, n, "%s", g_spawnStat[it.spawn - 1]);
        break;
    default: break;
    }
}

static void Save(const Item& it)
{
    char buf[32];
    if (it.type == IT_FLOAT && it.dynF) { Motion_SaveHeldWeapon(); return; }
    if (!it.key) return;
    if (it.type == IT_FLOAT)       snprintf(buf, sizeof(buf), "%.3f", *it.f);
    else if (it.type == IT_BOOL)   snprintf(buf, sizeof(buf), "%d", *it.b ? 1 : 0);
    else if (it.type == IT_CHOICE) snprintf(buf, sizeof(buf), "%d", *it.i);
    else return;
    WritePrivateProfileStringA("VR", it.key, buf, g_iniPath);
}

static void Change(int dir, int repeatCount)
{
    Item& it = g_list[g_sel];
    switch (it.type) {
    case IT_FLOAT: {
        float* p = FloatPtr(it);
        if (!p) return;
        float mult = repeatCount > 12 ? 5.0f : 1.0f;              // hold to go faster
        float v = *p + dir * it.step * mult;
        v = roundf(v / it.step) * it.step;
        if (v < it.mn) v = it.mn; if (v > it.mx) v = it.mx;
        *p = v;
        break;
    }
    case IT_BOOL:   if (repeatCount == 0) *it.b = !*it.b; break;
    case IT_CHOICE: {
        if (repeatCount) return;
        int k = 0;
        for (; k < it.nChoices; ++k) if (*it.i == it.values[k]) break;
        k = (k + dir + it.nChoices) % it.nChoices;
        *it.i = it.values[k];
        break;
    }
    default: return;
    }
    Save(it);
    VR_SettingsChanged();
    char v[64]; ValueText(it, v, sizeof(v));
    Log("Menu: %s = %s", it.label, v);
    g_dirty = true;
}

static void Activate()
{
    Item& it = g_list[g_sel];
    if (it.type == IT_ACTION && it.action) { Log("Menu: %s", it.label); it.action(); g_dirty = true; }
    else if (it.type == IT_BOOL || it.type == IT_CHOICE) Change(+1, 0);
}

// ------------------------------------------------------------------ the laser pointer (laser.cpp)
// Where it points: a row (or -1) and which part of it - the row itself, a value's < or > (its left and right ends), or
// the "more above / below" strips over and under the rows.
enum { LZ_NONE = -9, LZ_ROW = 0, LZ_DEC = -1, LZ_INC = 1, LZ_UP = 2, LZ_DOWN = 3 };
static const int kArrowW = 40;            // the < and > of a value: its first and last 40 pixels
static bool  g_lzOn = false, g_lzHeld = false;
static int   g_lzRow = -1, g_lzZone = LZ_NONE, g_lzReps = 0;
static int   g_lzLine = -1;               // the line of the menu it's on (a row under it changes as the list scrolls)
static DWORD g_lzNext = 0;
static void  LaserForget() { g_lzOn = false; g_lzHeld = false; g_lzRow = -1; g_lzZone = LZ_NONE; g_lzLine = -1; }
static bool  Adjustable(const Item& it) { return it.type == IT_FLOAT || it.type == IT_CHOICE || it.type == IT_BOOL; }
static const char* PressHint() { return g_cfg.laserPointer ? "trigger / A" : "press A"; }

// ------------------------------------------------------------------ drawing
static void Fill(int x, int y, int w, int h, COLORREF c)
{
    RECT r = { x, y, x + w, y + h };
    HBRUSH b = CreateSolidBrush(c); FillRect(g_dc, &r, b); DeleteObject(b);
}
static void Text(HFONT f, COLORREF c, int x, int y, int w, int h, const char* s, UINT fmt)
{
    SelectObject(g_dc, f); SetTextColor(g_dc, c);
    RECT r = { x, y, x + w, y + h };
    DrawTextA(g_dc, s, -1, &r, fmt | DT_NOPREFIX);
}

static void Redraw()
{
    const COLORREF bg = RGB(18, 22, 28), panel = RGB(28, 34, 42), accent = RGB(232, 160, 48),
                   text = RGB(225, 228, 232), dim = RGB(140, 150, 160), selBg = RGB(40, 78, 96), val = RGB(120, 220, 240);
    Fill(0, 0, W, H, bg);
    Fill(0, 0, W, 8, accent);
    if (g_page == 2) {                                     // body calibration: a T to copy, and how it's going
        char lines[4][160];
        int phase = Motion_BodyCalStatus(lines);
        Text(g_fTitle, text, 36, 22, W - 72, 60, "RCVR  BODY CALIBRATION", DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        // the figure: a T, green while you hold it, done = filled
        COLORREF fig = phase == 3 ? RGB(120, 230, 140) : phase == 2 ? accent : dim;
        int cx = W / 2, top = 150;
        HPEN pen = CreatePen(PS_SOLID, 14, fig); HGDIOBJ old = SelectObject(g_dc, pen);
        HBRUSH hb = CreateSolidBrush(fig); HGDIOBJ oldB = SelectObject(g_dc, hb);
        Ellipse(g_dc, cx - 34, top, cx + 34, top + 68);                                   // head
        MoveToEx(g_dc, cx, top + 80, nullptr); LineTo(g_dc, cx, top + 300);               // body
        MoveToEx(g_dc, cx - 260, top + 120, nullptr); LineTo(g_dc, cx + 260, top + 120);  // arms out
        MoveToEx(g_dc, cx, top + 300, nullptr); LineTo(g_dc, cx - 70, top + 470);         // legs
        MoveToEx(g_dc, cx, top + 300, nullptr); LineTo(g_dc, cx + 70, top + 470);
        SelectObject(g_dc, old); SelectObject(g_dc, oldB); DeleteObject(pen); DeleteObject(hb);
        int ty = 680;
        Text(g_fItem, text, 36, ty, W - 72, 90, lines[0], DT_CENTER | DT_WORDBREAK);
        Text(g_fItem, phase == 3 ? RGB(120, 230, 140) : phase == 2 ? accent : val, 36, ty + 100, W - 72, 90, lines[1], DT_CENTER | DT_WORDBREAK);
        Text(g_fSmall, dim, 36, ty + 200, W - 72, 90, lines[2], DT_CENTER | DT_WORDBREAK);
        Fill(24, H - 140, W - 48, 2, RGB(60, 70, 80));
        Text(g_fSmall, text, 36, H - 130, W - 72, 64,
             "Face forward, stand tall, arms straight and level with your shoulders. It's measured once you hold still for a second.",
             DT_LEFT | DT_WORDBREAK);
        Text(g_fSmall, dim, 36, H - 60, W - 72, 50, "A / trigger: measure again    B: back to the settings", DT_LEFT | DT_SINGLELINE);
        GdiFlush();
        for (int i = 0; i < W * H; ++i) g_bits[i] |= 0xFF000000u;
        return;
    }
    if (g_page == 1) {
        g_spawnPlayer = Motion_SpawnStatus(g_spawnStat, 32);
        Text(g_fTitle, text, 36, 22, W - 72, 60, "RCVR  WEAPONS", DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        Text(g_fSmall, g_spawnPlayer ? dim : RGB(230, 110, 100), 36, 22, W - 72, 60,
             g_spawnPlayer ? "any gun or turret, anywhere" : "only in a mission", DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
    } else {
        Text(g_fTitle, text, 36, 22, W - 72, 60, "RCVR  SETTINGS", DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        Text(g_fSmall, dim, 36, 22, W - 72, 60, "RCVR " RCVR_VERSION "  -  changes save automatically", DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
    }

    if (g_sel < g_scroll) g_scroll = g_sel;
    if (g_sel >= g_scroll + ROWS) g_scroll = g_sel - ROWS + 1;
    if (!g_lzOn && g_scroll > 0 && g_list[g_scroll - 1].type == IT_HEADER && g_sel - (g_scroll - 1) < ROWS) --g_scroll;   // keep the
                                       // section title visible (not under the laser: the row under it would move)

    for (int r = 0; r < ROWS && g_scroll + r < g_count; ++r) {
        int idx = g_scroll + r;
        const Item& it = g_list[idx];
        int y = TOP + r * ROWH;
        if (it.type == IT_HEADER) {
            if (it.label[0]) {
                Text(g_fSmall, accent, 36, y + 10, W - 72, ROWH - 10, it.label, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
                Fill(36, y + ROWH - 4, W - 72, 2, RGB(70, 60, 40));
            }
            continue;
        }
        bool sel = idx == g_sel;
        if (sel) { Fill(24, y + 2, W - 48, ROWH - 4, selBg); Fill(24, y + 2, 6, ROWH - 4, accent); }
        else     Fill(24, y + 2, W - 48, ROWH - 4, panel);
        Text(g_fItem, text, 48, y, W * 6 / 10 - 48, ROWH, it.label, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
        char v[64]; ValueText(it, v, sizeof(v));
        int x0 = W * 6 / 10, x1 = W - 48;                  // the value's part of the row
        if (v[0]) {
            char shown[80];
            snprintf(shown, sizeof(shown), "%s", v);
            COLORREF vc = it.type == IT_BOOL ? (*it.b ? RGB(120, 230, 140) : RGB(230, 110, 100)) : val;
            if (it.spawn && sel) { snprintf(shown, sizeof(shown), "%s    %s", v, PressHint()); vc = accent; }
            if (sel && Adjustable(it) && !it.spawn) {
                // picked: the value between its < and > (buttons for the laser, lit while it points at one)
                bool lit = g_lzOn && g_lzRow == idx;
                bool hiDec = lit && g_lzZone == LZ_DEC, hiInc = lit && g_lzZone == LZ_INC;
                if (hiDec) Fill(x0, y + 7, kArrowW, ROWH - 14, RGB(64, 112, 136));
                if (hiInc) Fill(x1 - kArrowW, y + 7, kArrowW, ROWH - 14, RGB(64, 112, 136));
                Text(g_fItem, hiDec ? text : accent, x0, y, kArrowW, ROWH, "<", DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                Text(g_fItem, hiInc ? text : accent, x1 - kArrowW, y, kArrowW, ROWH, ">", DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                Text(g_fItem, vc, x0 + kArrowW, y, x1 - x0 - 2 * kArrowW, ROWH, shown, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
            } else Text(g_fItem, vc, x0, y, x1 - x0, ROWH, shown, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
        } else if (it.type == IT_ACTION) {
            Text(g_fItem, sel ? accent : dim, x0, y, x1 - x0, ROWH, sel ? PressHint() : "", DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
        }
    }
    // scroll hints
    if (g_scroll > 0) {
        bool hi = g_lzOn && g_lzZone == LZ_UP;
        Text(g_fSmall, hi ? accent : dim, 0, TOP - 30, W - 40, 28, hi ? "more above - click to scroll up" : "more above", DT_RIGHT | DT_SINGLELINE);
    }
    if (g_scroll + ROWS < g_count) {
        bool hi = g_lzOn && g_lzZone == LZ_DOWN;
        Text(g_fSmall, hi ? accent : dim, 0, TOP + ROWS * ROWH, W - 40, 28, hi ? "more below - click to scroll down" : "more below", DT_RIGHT | DT_SINGLELINE);
    }

    // help box (a long help in a smaller type, so it all fits)
    int hy = H - HELPH, helpH = HELPH - 66;
    Fill(24, hy, W - 48, 2, RGB(60, 70, 80));
    const char* help = g_list[g_sel].help ? g_list[g_sel].help : "";
    HFONT hf = g_fSmall;
    {
        RECT m = { 0, 0, W - 72, 0 };
        SelectObject(g_dc, g_fSmall);
        DrawTextA(g_dc, help, -1, &m, DT_LEFT | DT_WORDBREAK | DT_NOPREFIX | DT_CALCRECT);
        if (m.bottom > helpH && g_fHelp) hf = g_fHelp;
    }
    Text(hf, text, 36, hy + 10, W - 72, helpH, help, DT_LEFT | DT_WORDBREAK);
    Text(g_fSmall, dim, 36, H - 54, W - 72, 50,
         g_cfg.laserPointer ?
             (g_page == 1 ? "Point + trigger: take it    Stick up/down: choose    A: take it    B or - : close"
                          : "Point + trigger: pick, toggle, < >    Stick: choose / change    A: toggle    B: close") :
             (g_page == 1 ? "Stick up/down: choose    A / trigger: take it    B or - : close        Keyboard: numpad 8 2, 5"
                          : "Stick up/down: choose    Stick left/right: change    A / trigger: toggle    B: close        Keyboard: numpad 8 2 4 6, 5"),
         DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS);

    GdiFlush();
    for (int i = 0; i < W * H; ++i) g_bits[i] |= 0xFF000000u;   // GDI leaves alpha at 0
}

static void Upload()
{
    ID3D11DeviceContext* ctx = VR_D3D11Context();
    vr::IVROverlay* ovl = VR_OverlayIface();
    if (!ctx || !ovl || !g_menuTex) return;
    ctx->UpdateSubresource(g_menuTex, 0, nullptr, g_bits, W * 4, 0);
    ctx->Flush();
    vr::Texture_t t = { g_menuTex, vr::TextureType_DirectX, vr::ColorSpace_Gamma };
    ovl->SetOverlayTexture(g_menuOvl, &t);
}

// ------------------------------------------------------------------ public
bool Menu_IsOpen() { return g_open; }

static void SetPage(int p)
{
    if (p == g_page) return;
    if (g_page == 2) Motion_BodyCalStop();              // (leaving the body calibration's page stops it)
    g_pageSel[g_page] = g_sel; g_pageScroll[g_page] = g_scroll;
    g_page = p;
    LaserForget();
    g_list = p == 1 ? g_wItems : p == 3 ? g_sItems : g_items; g_count = p == 1 ? kNumWItems : p == 3 ? kNumSItems : kNumItems;
    g_sel = g_pageSel[p]; g_scroll = g_pageScroll[p];
    if (g_sel <= 0 || g_sel >= g_count || g_list[g_sel].type == IT_HEADER) g_sel = 1;
    g_dirty = true;
}
static void ActWeaponsPage()  { SetPage(1); }
static void ActBodyCal()      { SetPage(2); Motion_BodyCalStart(); }
static void ActSettingsPage() { SetPage(0); }
static void ActSignPage()     { SetPage(3); }
template <int N> static void ActSpawn()
{
    Motion_SpawnRequest(N);
    if ((N < 11 || N >= 16) && g_spawnPlayer && g_open) Menu_Toggle();   // a gun: the menu goes, the gun comes out in your hand
                                                                         // (a turret: the menu goes, you're on it)
}

void Menu_ToggleWeapons()
{
    if (g_open && g_page == 1) { Menu_Toggle(); return; }
    SetPage(1);
    if (!g_open) Menu_Toggle();
    if (!g_open) SetPage(0);                  // couldn't open (no overlay): numpad + still opens the settings
}

void Menu_Toggle()
{
    if (!Init()) return;
    g_open = !g_open;
    vr::IVROverlay* ovl = VR_OverlayIface();
    if (g_open) {
        g_card = false; ovl->SetOverlayWidthInMeters(g_menuOvl, kMenuWidth);   // (from the calibration's card, if it's up)
        if (g_sel <= 0 || g_sel >= g_count || g_list[g_sel].type == IT_HEADER) g_sel = 1;
        VR_PlaceOverlay(g_menuOvl, 1.1f, 0.15f);
        g_dirty = true;
        Redraw(); Upload(); g_dirty = false;
        ovl->ShowOverlay(g_menuOvl);
        Log(g_page == 1 ? "Menu opened (weapon spawner)" : "Menu opened");
    } else {
        ovl->HideOverlay(g_menuOvl);
        LaserForget();
        Log("Menu closed");
        Motion_BodyCalStop();
        Motion_SwallowButtons();          // the button that closed it doesn't reach the game
        SetPage(0);                       // numpad + / the right stick held in open the settings next time
    }
}

static void ActClose() { if (g_open) Menu_Toggle(); }
static void ActCalibrate()
{
    if (!Motion_CanCalibrate()) return;               // (no gun yet, or on the game's menus: the row says "in a mission")
    if (g_open) Menu_Toggle();
    Motion_ToggleCalibration();
}

// (v164) While a gun is being calibrated (motion.cpp) the menu is closed: its panel shows the controls instead, smaller
// and off to your free hand's side, clear of the gun - and above all how to finish.
static void DrawCard()
{
    const COLORREF bg = RGB(18, 22, 28), accent = RGB(232, 160, 48), text = RGB(225, 228, 232), dim = RGB(140, 150, 160), val = RGB(120, 220, 240);
    const bool lh = g_cfg.leftHanded;
    const char* gunStick = lh ? "Left stick" : "Right stick"; const char* offStick = lh ? "Right stick" : "Left stick";
    char big[128], a[96], b[96];
    Fill(0, 0, W, H, bg);
    Fill(0, 0, W, 8, accent);
    Text(g_fTitle, text, 36, 26, W - 72, 60, "RCVR  MOVE THE GUN IN YOUR HAND", DT_LEFT | DT_VCENTER | DT_SINGLELINE);
    Fill(24, 110, W - 48, 150, RGB(40, 78, 96)); Fill(24, 110, 8, 150, accent);
    snprintf(big, sizeof(big), "HOLD THE %s STICK IN", lh ? "LEFT" : "RIGHT");
    Text(g_fTitle, accent, 56, 122, W - 112, 64, big, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
    Text(g_fItem, text, 56, 192, W - 112, 50, "for a second: saves it and gives you your buttons back", DT_LEFT | DT_VCENTER | DT_SINGLELINE);
    int y = 300;
    auto row = [&](const char* k, const char* v) {
        Text(g_fItem, val, 56, y, 400, 52, k, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        Text(g_fItem, text, 460, y, W - 496, 52, v, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        y += 56;
    };
    row(gunStick, "forward / back, left / right");
    row(offStick, "up / down, turn left / right");
    row(lh ? "X / Y" : "A / B", "tilt the barrel");
    row(lh ? "A / B" : "X / Y", "roll");
    snprintf(a, sizeof(a), "%s grip held", lh ? "Right" : "Left"); snprintf(b, sizeof(b), "%s up / down: size", lh ? "left stick" : "right stick");
    row(a, b);
    y += 20;
    Text(g_fSmall, accent, 56, y, W - 112, 40, "QUICK 90 DEGREE TURNS", DT_LEFT | DT_VCENTER | DT_SINGLELINE); y += 46;
    snprintf(a, sizeof(a), "Click %s stick", lh ? "left" : "right"); row(a, "turn");
    snprintf(a, sizeof(a), "Click %s stick", lh ? "right" : "left"); row(a, "roll");
    row(lh ? "Left trigger" : "Right trigger", "tilt");
    Fill(24, H - 190, W - 48, 2, RGB(60, 70, 80));
    Text(g_fSmall, dim, 56, H - 176, W - 112, 160,
         "Saved for this gun only. To undo it: RCVR menu, WEAPONS, \"Reset held gun to defaults\".\nF12 or opening the RCVR menu (numpad +) "
         "saves and finishes too.", DT_LEFT | DT_WORDBREAK);
    GdiFlush();
    for (int i = 0; i < W * H; ++i) g_bits[i] |= 0xFF000000u;
}
void Menu_CalibCard(bool on)
{
    if (!on) {
        if (!g_card) return;
        g_card = false;
        if (g_open) return;                           // (the menu has the panel now)
        if (vr::IVROverlay* ovl = VR_OverlayIface()) ovl->HideOverlay(g_menuOvl);
        return;
    }
    if (g_open || !Init()) return;
    vr::IVROverlay* ovl = VR_OverlayIface();
    if (!ovl) return;
    g_card = true;
    ovl->SetOverlayWidthInMeters(g_menuOvl, kCardWidth);
    VR_PlaceOverlay(g_menuOvl, 1.0f, 0.10f, g_cfg.leftHanded ? 32.0f : -32.0f);
    DrawCard(); Upload();
    ovl->ShowOverlay(g_menuOvl);
}

// dy: -1 up, +1 down; dx: -1 / +1 change; select; back. repeat = how many auto-repeats so far.
void Menu_Nav(int dy, int dx, bool select, bool back, int repeat)
{
    if (!g_open) return;
    if (g_page == 2) {                                 // body calibration: B back to the settings, A measures again
        if (back) { Motion_BodyCalStop(); SetPage(0); return; }
        char ln[4][160];
        if (select && repeat == 0 && Motion_BodyCalStatus(ln) == 3) { Motion_BodyCalStart(); g_dirty = true; }   // (not mid-T: you're gripping; not straight after)
        return;
    }
    if (back) { if (g_page == 3) SetPage(0); else Menu_Toggle(); return; }
    if (dy) {
        int s = g_sel;
        do { s += dy; } while (s >= 0 && s < g_count && g_list[s].type == IT_HEADER);
        if (s >= 0 && s < g_count) { g_sel = s; g_dirty = true; }
    }
    if (dx) Change(dx, repeat);
    if (select) Activate();
}

// Once per frame (from Present).
void Menu_Update()
{
    if (!g_open) return;
    static DWORD lastRedraw = 0;
    if (g_page == 2) {                                      // the body calibration's status: redrawn when it changes
        static char last[4][160]; char now[4][160];
        int ph = Motion_BodyCalStatus(now);
        static int lastPh = -1;
        if ((ph != lastPh || memcmp(now, last, sizeof(now))) && (ph != lastPh || GetTickCount() - lastRedraw > 150)) {
            memcpy(last, now, sizeof(now)); lastPh = ph; g_dirty = true;   // (at most ~7 redraws a second while it changes)
        }
    }
    DWORD every = g_page == 2 ? 2000 : 500;
    if (g_dirty || GetTickCount() - lastRedraw > every) {     // also refresh values changed elsewhere (held gun etc.)
        Redraw(); Upload(); g_dirty = false; lastRedraw = GetTickCount();
    }
}

// ------------------------------------------------------------------ the laser pointer (laser.cpp)
vr::VROverlayHandle_t Menu_LaserTarget(int* texW, int* texH)
{
    if (!g_open || g_menuOvl == vr::k_ulOverlayHandleInvalid) return vr::k_ulOverlayHandleInvalid;
    *texW = W; *texH = H;
    return g_menuOvl;
}
// The row (or -1) at x, y of the menu's picture, and the part of it (LZ_...).
static int LaserSpot(float x, float y, int* zone)
{
    *zone = LZ_NONE;
    if (x < 24 || x > W - 24) return -1;
    if (y >= TOP - 34 && y < TOP) { if (g_scroll > 0) *zone = LZ_UP; return -1; }
    int bottom = TOP + ROWS * ROWH;
    if (y >= bottom && y < bottom + 30) { if (g_scroll + ROWS < g_count) *zone = LZ_DOWN; return -1; }
    if (y < TOP || y >= bottom) return -1;
    int idx = g_scroll + (int)((y - TOP) / ROWH);
    if (idx < 0 || idx >= g_count || g_list[idx].type == IT_HEADER) return -1;
    *zone = LZ_ROW;
    const Item& it = g_list[idx];
    int x0 = W * 6 / 10, x1 = W - 48;
    if (Adjustable(it) && !it.spawn && x >= x0 && x <= x1 + 24) *zone = x < (x0 + x1) / 2 ? LZ_DEC : LZ_INC;
    return idx;
}
// A page up or down: the rows move by all but one, the pick stays on one you can see.
static void ScrollPage(int dir)
{
    int maxScroll = g_count - ROWS; if (maxScroll < 0) maxScroll = 0;
    int to = g_scroll + dir * (ROWS - 1);
    if (to < 0) to = 0; if (to > maxScroll) to = maxScroll;
    g_scroll = to;
    if (g_sel < g_scroll || g_sel >= g_scroll + ROWS) {
        int s = dir > 0 ? g_scroll : g_scroll + ROWS - 1;
        if (s >= g_count) s = g_count - 1;
        while (s >= g_scroll && s < g_scroll + ROWS && s >= 0 && s < g_count && g_list[s].type == IT_HEADER) s += dir > 0 ? 1 : -1;
        if (s >= 0 && s < g_count && g_list[s].type != IT_HEADER) g_sel = s;
    }
    g_dirty = true;
}
static void LaserClick(int row, int zone, int reps)
{
    if (zone == LZ_UP || zone == LZ_DOWN) { if (!reps) ScrollPage(zone == LZ_UP ? -1 : 1); return; }
    if (row < 0) return;
    g_sel = row; g_dirty = true;
    if (zone == LZ_DEC || zone == LZ_INC) { Change(zone, reps); return; }
    if (!reps) Activate();
}
int Menu_Laser(bool on, float x, float y, bool pressed, bool down)
{
    if (!g_open) { g_lzOn = false; return 0; }
    if (!on) {
        if (g_lzOn) { LaserForget(); g_dirty = true; }
        return 0;
    }
    if (g_page == 2) {                                   // the body calibration: the trigger measures again (as A does)
        g_lzOn = true;
        if (pressed) { Menu_Nav(0, 0, true, false, 0); return 2; }
        return 0;
    }
    int r = 0, zone;
    int row = LaserSpot(x, y, &zone);
    int line = y >= TOP && y < TOP + ROWS * ROWH ? (int)((y - TOP) / ROWH) : -1;
    // onto another line of the menu: the row there is picked. (Only then: the stick can move the pick off it, and a list
    // scrolled by the stick under a still laser keeps the stick's pick.)
    if (!g_lzOn || line != g_lzLine || zone != g_lzZone) {
        if (row >= 0 && (!g_lzOn || line != g_lzLine) && row != g_sel) { g_sel = row; r |= 1; }
        g_lzOn = true; g_lzLine = line; g_lzZone = zone; g_dirty = true;
    }
    if (row != g_lzRow) { g_lzRow = row; g_dirty = true; }
    DWORD now = GetTickCount();
    if (pressed) {
        g_lzHeld = true; g_lzReps = 0; g_lzNext = now + 380;
        LaserClick(row, zone, 0);
        r |= 2;
    } else if (down && g_lzHeld && row >= 0 && (zone == LZ_DEC || zone == LZ_INC) && now >= g_lzNext) {
        ++g_lzReps; g_lzNext = now + (g_lzReps > 12 ? 40 : 110);       // held on a < or >: it keeps going, faster after a while
        LaserClick(row, zone, g_lzReps);
    }
    if (!down) g_lzHeld = false;
    return r;
}
