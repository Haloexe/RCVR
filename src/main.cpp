// RCVR - d3d8.dll for Republic Commando. The game is Direct3D 8; the bundled
// d3d8to9 (crosire) translates it to Direct3D 9, whose device we hook for VR
// output (Present/Reset/SetTransform). Also installs the Unreal camera hook.
#include "common.h"
#include "art.h"
#include "rcvr_ex.h"
#include <stdio.h>
#include <stdarg.h>
#include <math.h>

Config g_cfg;
char   g_iniPath[MAX_PATH] = {};

static HMODULE g_self    = nullptr;
static HMODULE g_realD3D = nullptr;
static FILE*   g_log     = nullptr;
static bool    g_logClosed = false;              // the dll is being unloaded: no more logging (nor a new log file)
static void*   g_veh     = nullptr;
static char    g_dir[MAX_PATH] = {};   // folder that contains this dll (the game's System folder)
const char* RCVR_Dir() { return g_dir; }       // (gametex.cpp: the game's packages are found from here)

// ============================================================ logging
void Log(const char* fmt, ...)
{
    if (g_logClosed) return;
    if (!g_log) {
        char path[MAX_PATH];
        snprintf(path, sizeof(path), "%srcvr.log", g_dir);
        char prev[MAX_PATH];                       // keep the last session's log (a crash's log survives a restart)
        snprintf(prev, sizeof(prev), "%srcvr_prev.log", g_dir);
        MoveFileExA(path, prev, MOVEFILE_REPLACE_EXISTING);
        g_log = fopen(path, "w");
        if (!g_log) return;
    }
    SYSTEMTIME t; GetLocalTime(&t);
    fprintf(g_log, "[%02d:%02d:%02d.%03d] ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
    va_list ap; va_start(ap, fmt); vfprintf(g_log, fmt, ap); va_end(ap);
    fputc('\n', g_log);
    fflush(g_log);
}

// ============================================================ config
static bool  IniBool (const char* ini, const char* k, bool d)  { return GetPrivateProfileIntA("VR", k, d ? 1 : 0, ini) != 0; }
static int   IniInt  (const char* ini, const char* k, int d)    // accepts decimal or 0x hex
{
    char buf[64];
    GetPrivateProfileStringA("VR", k, "", buf, sizeof(buf), ini);
    return buf[0] ? (int)strtol(buf, nullptr, 0) : d;
}
// A number as it's written in rcvr.ini, or `d` where there's none. (Before v163 a key left empty, "WorldScale=", was
// read as 0 - no head or hand movement at all - and "0,35" as 0: many write their decimals with a comma.)
float RCVR_ParseFloat(const char* s, float d)
{
    char b[64]; char* end = nullptr;
    snprintf(b, sizeof(b), "%s", s ? s : "");
    double v = strtod(b, &end);
    if (*end == ',' && end[1] >= '0' && end[1] <= '9' && !strchr(b, '.')) { *end = '.'; v = strtod(b, &end); }
    return end == b || !(v > -1.0e9 && v < 1.0e9) ? d : (float)v;      // (no number there, or not one that can be meant)
}
static float IniFloat(const char* ini, const char* k, float d)
{
    char buf[64];
    GetPrivateProfileStringA("VR", k, "", buf, sizeof(buf), ini);
    return RCVR_ParseFloat(buf, d);
}

void LoadConfig(const char* ini)
{
    Config c;
    c.enabled            = IniBool (ini, "Enabled",            c.enabled);
    c.stereoMode         = IniInt  (ini, "Stereo",             c.stereoMode);
    if (c.stereoMode < 0 || c.stereoMode > 2) c.stereoMode = 2;
    c.positionalTracking = IniBool (ini, "PositionalTracking", c.positionalTracking);
    c.useGamePitch       = IniBool (ini, "UseGamePitch",       c.useGamePitch);
    c.invertRoll         = IniBool (ini, "InvertRoll",         c.invertRoll);
    c.invertPosition     = IniBool (ini, "InvertPosition",     c.invertPosition);
    c.worldScale         = IniFloat(ini, "WorldScale",         c.worldScale);
    if (!(c.worldScale >= 10.0f && c.worldScale <= 1000.0f)) c.worldScale = 95.0f;   // (0 would divide by it all over)
    c.ipdScale           = IniFloat(ini, "IPDScale",           c.ipdScale);
    if (!(c.ipdScale >= 0.0f && c.ipdScale <= 10.0f)) c.ipdScale = 1.0f;
    c.swapEyes           = IniBool (ini, "SwapEyes",           c.swapEyes);
    c.worldSize          = IniFloat(ini, "WorldSize",          c.worldSize);
    if (c.worldSize < 25.0f || c.worldSize > 400.0f) c.worldSize = 100.0f;
    c.exactProjection    = IniBool (ini, "ExactProjection",    c.exactProjection);
    c.viewTrim           = IniFloat(ini, "ViewTrim",           c.viewTrim);
    if (c.viewTrim < 0.5f || c.viewTrim > 1.5f) c.viewTrim = 1.0f;
    c.renderScale        = IniFloat(ini, "RenderScale",        c.renderScale);
    if (!(c.renderScale >= 1.0f)) c.renderScale = 1.0f;      // (also catches NaN)
    if (c.renderScale > 5.0f) c.renderScale = 5.0f;          // (3 before v164)
    c.gameFov            = IniFloat(ini, "GameFOV",            c.gameFov);
    c.forceFov           = IniFloat(ini, "ForceFOV",           c.forceFov);
    c.recenterKey        = IniInt  (ini, "RecenterKey",        c.recenterKey);
    c.toggleKey          = IniInt  (ini, "ToggleKey",          c.toggleKey);
    c.screenKey          = IniInt  (ini, "ScreenKey",          c.screenKey);
    c.stereoKey          = IniInt  (ini, "StereoKey",          c.stereoKey);
    c.menuKey            = IniInt  (ini, "MenuKey",            c.menuKey);
    c.weaponMenuKey      = IniInt  (ini, "WeaponMenuKey",      c.weaponMenuKey);
    c.multiThread        = IniBool (ini, "MultiThreaded",      c.multiThread);
    c.gpuShare           = IniBool (ini, "GpuFrameSharing",    c.gpuShare);
    c.gpuShareWait       = IniBool (ini, "GpuFrameSharingWait", c.gpuShareWait);
    c.lockToRefresh      = IniBool (ini, "LockToRefresh",      c.lockToRefresh);
    c.monitorLimit       = IniBool (ini, "MonitorLimit",       c.monitorLimit);
    c.screenPace         = IniBool (ini, "ScreenPace",         c.screenPace);
    c.laserPointer       = IniBool (ini, "LaserPointer",       c.laserPointer);
    c.stickWeaponSwitch  = IniBool (ini, "StickWeaponSwitch",  c.stickWeaponSwitch);
    c.scaleUpKey         = IniInt  (ini, "ScaleUpKey",         c.scaleUpKey);
    c.scaleDownKey       = IniInt  (ini, "ScaleDownKey",       c.scaleDownKey);
    c.zoomInKey          = IniInt  (ini, "ZoomInKey",          c.zoomInKey);
    c.zoomOutKey         = IniInt  (ini, "ZoomOutKey",         c.zoomOutKey);
    c.abKey              = IniInt  (ini, "ZoomABKey",          c.abKey);
    c.posKey             = IniInt  (ini, "PositionKey",        c.posKey);
    c.invPosKey          = IniInt  (ini, "InvertPositionKey",  c.invPosKey);
    c.invRollKey         = IniInt  (ini, "InvertRollKey",      c.invRollKey);
    c.screenDistance     = IniFloat(ini, "ScreenDistance",     c.screenDistance);
    c.motionControls     = IniBool (ini, "MotionControls",     c.motionControls);
    c.leftHanded         = IniBool (ini, "LeftHanded",         c.leftHanded);
    c.twoHanded          = IniBool (ini, "TwoHanded",          c.twoHanded);
    c.twoHandReach       = IniFloat(ini, "TwoHandReach",       c.twoHandReach);
    if (!(c.twoHandReach >= 50.0f)) c.twoHandReach = 50.0f; if (c.twoHandReach > 400.0f) c.twoHandReach = 400.0f;
    c.twoHandKeep        = IniBool (ini, "TwoHandKeep",        c.twoHandKeep);
    c.aimPitch           = IniFloat(ini, "AimPitch",           c.aimPitch);
    c.aimFollowsGun      = IniBool (ini, "AimFollowsGun",      c.aimFollowsGun);
    c.boltHide           = IniFloat(ini, "BoltHide",           c.boltHide);
    if (!(c.boltHide >= 0.0f)) c.boltHide = 0.0f; if (c.boltHide > 300.0f) c.boltHide = 300.0f;
    c.shotsDownBarrel    = IniBool (ini, "ShotsDownBarrel",    c.shotsDownBarrel);
    c.boltFullSpeed      = IniBool (ini, "BoltFullSpeed",      c.boltFullSpeed);
    c.boltFromGun        = IniBool (ini, "BoltFromGun",        c.boltFromGun);
    c.visionBlur         = IniBool (ini, "VisionBlur",         c.visionBlur);
    c.aimConvergence     = IniFloat(ini, "AimConvergence",     c.aimConvergence);
    c.muzzleForward      = IniFloat(ini, "MuzzleForward",      c.muzzleForward);
    c.snapTurn           = IniBool (ini, "SnapTurn",           c.snapTurn);
    c.snapAngle          = IniFloat(ini, "SnapAngle",          c.snapAngle);
    c.smoothTurnSpeed    = IniFloat(ini, "SmoothTurnSpeed",    c.smoothTurnSpeed);
    c.moveRelativeTo     = IniInt  (ini, "MoveRelativeTo",     c.moveRelativeTo);
    c.gripForward        = IniFloat(ini, "GripForward",        c.gripForward);
    c.gripRight          = IniFloat(ini, "GripRight",          c.gripRight);
    c.gripUp             = IniFloat(ini, "GripUp",             c.gripUp);
    c.calibKey           = IniInt  (ini, "CalibrateKey",       c.calibKey);
    c.haptics            = IniBool (ini, "Haptics",            c.haptics);
    c.hapticJump         = IniBool (ini, "HapticJump",         c.hapticJump);
    c.hapticHits         = IniBool (ini, "HapticHits",         c.hapticHits);
    c.hapticExplosions   = IniBool (ini, "HapticExplosions",   c.hapticExplosions);
    c.hapticFootsteps    = IniBool (ini, "HapticFootsteps",    c.hapticFootsteps);
    c.hapticStrength     = IniFloat(ini, "HapticStrength",     c.hapticStrength);
    if (!(c.hapticStrength >= 0.0f)) c.hapticStrength = 1.0f;
    if (c.hapticStrength > 2.0f) c.hapticStrength = 2.0f;
    c.moveSpeed          = IniFloat(ini, "MoveSpeed",          c.moveSpeed);
    c.crosshair          = IniBool (ini, "Crosshair",          c.crosshair);
    c.hideGameCrosshair  = IniBool (ini, "HideGameCrosshair",  c.hideGameCrosshair);
    c.crosshairSize      = IniFloat(ini, "CrosshairSize",      c.crosshairSize);
    c.hudFov             = IniFloat(ini, "HudFov",             c.hudFov);
    c.visorFov           = IniFloat(ini, "VisorFov",           c.visorFov);
    if (!(c.visorFov >= 0.0f)) c.visorFov = 100.0f; if (c.visorFov > 150.0f) c.visorFov = 150.0f;
    c.visorHeight        = IniFloat(ini, "VisorHeight",        c.visorHeight);
    if (!(c.visorHeight >= 0.70f && c.visorHeight <= 2.00f)) c.visorHeight = 1.0f;
    c.hudUp              = IniFloat(ini, "HudUp",              c.hudUp);
    c.hudWidth           = IniFloat(ini, "HudWidth",           c.hudWidth);
    c.squadHudInset      = IniFloat(ini, "SquadHudInset",      c.squadHudInset);
    if (!(c.squadHudInset >= 0.0f && c.squadHudInset <= 25.0f)) c.squadHudInset = 0.0f;
    c.fixVisorIcons      = IniBool (ini, "FixVisorIcons",      c.fixVisorIcons);
    c.hud3D              = IniBool (ini, "Hud3D",              c.hud3D);
    c.hudDistance        = IniFloat(ini, "HudDistance",        c.hudDistance);
    if (!(c.hudDistance >= 0.1f)) c.hudDistance = 0.1f; if (c.hudDistance > 10.0f) c.hudDistance = 10.0f;
    c.helmetDistance     = IniFloat(ini, "HelmetDistance",     c.helmetDistance);
    if (!(c.helmetDistance >= 0.1f)) c.helmetDistance = 0.1f; if (c.helmetDistance > 10.0f) c.helmetDistance = 10.0f;
    c.visorHud           = IniFloat(ini, "VisorHudSize",       c.visorHud);
    if (!(c.visorHud >= 40.0f)) c.visorHud = 40.0f; if (c.visorHud > 100.0f) c.visorHud = 100.0f;
    if (!(c.hudWidth >= 30.0f)) c.hudWidth = 30.0f; if (c.hudWidth > 150.0f) c.hudWidth = 150.0f;
    c.hands              = IniBool (ini, "Hands",              c.hands);
    c.thirdPersonWeapon  = IniBool (ini, "ThirdPersonWeapon",  c.thirdPersonWeapon);
    c.showBody           = IniBool (ini, "ShowBody",           c.showBody);
    c.bodyHands          = IniInt  (ini, "BodyHands",          c.bodyHands);
    if (c.bodyHands < 0 || c.bodyHands > 2) c.bodyHands = 1;
    c.bodyArmHinge       = IniBool (ini, "BodyArmHinge",       c.bodyArmHinge);
    c.bodyArmStretch     = IniInt  (ini, "BodyArmStretch",     c.bodyArmStretch);
    c.bodyPads           = IniInt  (ini, "BodyShoulderPads",   c.bodyPads);
    if (c.bodyPads < 0 || c.bodyPads > 2) c.bodyPads = 1;
    if (c.bodyArmStretch < 0) c.bodyArmStretch = 0; else if (c.bodyArmStretch > 100) c.bodyArmStretch = 100;
    {   // (the menu's choices: the nearest)
        static const int kv[] = { 0, 10, 25 };
        int best = 25, bd = 1 << 30;
        for (int x : kv) { int d = c.bodyArmStretch > x ? c.bodyArmStretch - x : x - c.bodyArmStretch; if (d < bd) { bd = d; best = x; } }
        c.bodyArmStretch = best;
    }
    c.commandoGloves     = IniBool (ini, "CommandoGloves",     c.commandoGloves);
    c.moddedAssetCompat  = IniBool (ini, "ModdedAssetCompat",  c.moddedAssetCompat);
    c.hideFrameFx        = IniBool (ini, "HideFrameFx",        c.hideFrameFx);
    c.screenTint         = IniBool (ini, "ScreenTint",         c.screenTint);
    c.gameVisor          = IniBool (ini, "GameVisor",          c.gameVisor);
    c.nightVision        = IniBool (ini, "NightVision",        c.nightVision);
    c.nightVisionVisor   = IniBool (ini, "NightVisionVisor",   c.nightVisionVisor);
    c.nightVisionGrain   = IniFloat(ini, "NightVisionGrain",   c.nightVisionGrain);
    c.nightVisionBright  = IniFloat(ini, "NightVisionBrightness", c.nightVisionBright);
    c.ammoCounter        = IniBool (ini, "AmmoCounter",        c.ammoCounter);
    c.actionAnims        = IniBool (ini, "ActionAnimations",   c.actionAnims);
    c.handSignals        = IniBool (ini, "HandSignals",        c.handSignals);
    c.signPushSpeed      = IniFloat(ini, "SignPushSpeed",      c.signPushSpeed);
    if (!(c.signPushSpeed >= 0.2f && c.signPushSpeed <= 4.0f)) c.signPushSpeed = 0.9f;
    c.signPushCm         = IniFloat(ini, "SignPushCm",         c.signPushCm);
    if (!(c.signPushCm >= 1.0f && c.signPushCm <= 40.0f)) c.signPushCm = 7.0f;
    c.signDropCm         = IniFloat(ini, "SignDropCm",         c.signDropCm);
    if (!(c.signDropCm >= 5.0f && c.signDropCm <= 80.0f)) c.signDropCm = 18.0f;
    c.signHighCm         = IniFloat(ini, "SignHighCm",         c.signHighCm);
    if (!(c.signHighCm >= -20.0f && c.signHighCm <= 80.0f)) c.signHighCm = 25.0f;
    c.signCircleDeg      = IniFloat(ini, "SignCircleDeg",      c.signCircleDeg);
    if (!(c.signCircleDeg >= 120.0f && c.signCircleDeg <= 720.0f)) c.signCircleDeg = 270.0f;
    c.signDoubleTapSec   = IniFloat(ini, "SignDoubleTapSec",   c.signDoubleTapSec);
    if (!(c.signDoubleTapSec >= 0.15f && c.signDoubleTapSec <= 1.0f)) c.signDoubleTapSec = 0.4f;
    c.signDump           = IniBool (ini, "SignDump",           c.signDump);
    c.orderKeepsGun      = IniBool (ini, "OrderKeepsGun",      c.orderKeepsGun);
    c.turrets            = IniBool (ini, "Turrets",            c.turrets);
    c.turretSpeed        = IniFloat(ini, "TurretSpeed",        c.turretSpeed);
    if (!(c.turretSpeed >= 0.25f && c.turretSpeed <= 4.0f)) c.turretSpeed = 1.5f;
    c.turretBody         = IniBool (ini, "TurretBody",         c.turretBody);
    c.gunshipBall        = IniBool (ini, "GunshipBall",        c.gunshipBall);
    c.atteFirstPerson    = IniBool (ini, "AtteFirstPerson",    c.atteFirstPerson);
    c.atteAim            = IniInt  (ini, "AtteAim",            c.atteAim);
    if (c.atteAim < 0 || c.atteAim > 1) c.atteAim = 0;
    c.atteViewUp         = IniFloat(ini, "AtteViewHeight",     c.atteViewUp);
    if (!(c.atteViewUp >= -0.3f && c.atteViewUp <= 0.6f)) c.atteViewUp = 0.15f;
    c.dualPistols        = IniBool (ini, "DualPistols",        c.dualPistols);
    c.physicalReload     = IniBool (ini, "PhysicalReload",     c.physicalReload);
    c.blasterChargingHandle = IniBool(ini, "BlasterChargingHandle", c.blasterChargingHandle);
    c.reloadFirst        = IniBool (ini, "ReloadFirst",        c.reloadFirst);
    c.magHoldFwd         = IniFloat(ini, "MagHoldForward",     c.magHoldFwd);
    c.magHoldIn          = IniFloat(ini, "MagHoldPalm",        c.magHoldIn);
    c.magHoldUp          = IniFloat(ini, "MagHoldUp",          c.magHoldUp);
    c.magHoldTilt        = IniFloat(ini, "MagHoldTilt",        c.magHoldTilt);
    c.roundHoldFwd       = IniFloat(ini, "RoundHoldForward",   c.roundHoldFwd);
    c.smgReloadVolume    = IniFloat(ini, "SmgReloadVolume",    c.smgReloadVolume);
    c.sgPumpVolume       = IniFloat(ini, "ShotgunPumpVolume",  c.sgPumpVolume);
    c.ccReloadVolume     = IniFloat(ini, "ConcussionReloadVolume", c.ccReloadVolume);
    c.bcReloadVolume     = IniFloat(ini, "BowcasterReloadVolume", c.bcReloadVolume);
    c.bcChargedShot      = IniBool (ini, "BowcasterChargedShot", c.bcChargedShot);
    c.rlSpareDrums       = IniInt  (ini, "RocketSpareDrums",   c.rlSpareDrums);
    if (c.rlSpareDrums < 0) c.rlSpareDrums = 0; else if (c.rlSpareDrums > 4) c.rlSpareDrums = 4;
    c.cellBlaster        = IniInt  (ini, "CellSizeBlaster",    c.cellBlaster);
    c.cellSniper         = IniInt  (ini, "CellSizeSniper",     c.cellSniper);
    {
        struct { const char* k; char* v; } snd[] = { { "ReloadSoundEject", c.sndEject }, { "ReloadSoundGrab", c.sndGrab },
            { "ReloadSoundEngage", c.sndEngage }, { "ReloadSoundSeat", c.sndSeat }, { "ReloadSoundDry", c.sndDry },
            { "ReloadSoundDrop", c.sndDrop }, { "ReloadSoundNoCell", c.sndNoMag },
            { "ReloadSoundRoundEngage", c.sndRoundEngage }, { "ReloadSoundRoundSeat", c.sndRoundSeat } };
        for (auto& s : snd) { char def[96]; snprintf(def, sizeof(def), "%s", s.v); GetPrivateProfileStringA("VR", s.k, def, s.v, 96, ini); }
    }
    c.holsters           = IniBool (ini, "Holsters",           c.holsters);
    c.reviveHolster      = IniBool (ini, "ReviveHolster",      c.reviveHolster);
    c.holsterReviveBack  = IniFloat(ini, "HolsterReviveBack",  c.holsterReviveBack);
    c.holsterReviveSide  = IniFloat(ini, "HolsterReviveSide",  c.holsterReviveSide);
    c.holsterReviveDown  = IniFloat(ini, "HolsterReviveDown",  c.holsterReviveDown);
    c.shoulderGripCycle  = IniBool (ini, "ShoulderGripCycle",  c.shoulderGripCycle);
    c.shoulderCycleHold  = IniFloat(ini, "ShoulderCycleHold",  c.shoulderCycleHold);
    if (!(c.shoulderCycleHold >= 0.25f && c.shoulderCycleHold <= 4.0f)) c.shoulderCycleHold = 1.5f;
    c.gripMode           = IniInt  (ini, "GripMode",           c.gripMode);
    c.fastSwap           = IniBool (ini, "FastWeaponSwap",     c.fastSwap);
    c.pickupToHand       = IniBool (ini, "PickupToHand",       c.pickupToHand);
    c.backEitherHand     = IniBool (ini, "BackGunEitherHand",  c.backEitherHand);
    c.holsterHipFwd      = IniFloat(ini, "HolsterHipForward",  c.holsterHipFwd);
    c.holsterHipSide     = IniFloat(ini, "HolsterHipSide",     c.holsterHipSide);
    c.holsterHipDown     = IniFloat(ini, "HolsterHipDown",     c.holsterHipDown);
    c.holsterShBack      = IniFloat(ini, "HolsterShoulderBack", c.holsterShBack);
    c.holsterShSide      = IniFloat(ini, "HolsterShoulderSide", c.holsterShSide);
    c.holsterShDown      = IniFloat(ini, "HolsterShoulderDown", c.holsterShDown);
    c.holsterRadius      = IniFloat(ini, "HolsterRadius",      c.holsterRadius);
    { char def[96]; snprintf(def, sizeof(def), "%s", c.sndHolster); GetPrivateProfileStringA("VR", "HolsterSound", def, c.sndHolster, 96, ini); }
    c.physicalAttachments = IniBool(ini, "PhysicalAttachments", c.physicalAttachments);
    c.chestFwd           = IniFloat(ini, "ModuleChestForward",  c.chestFwd);
    c.chestSniperSide    = IniFloat(ini, "SniperModuleSide",    c.chestSniperSide);
    c.chestSniperDown    = IniFloat(ini, "SniperModuleDown",    c.chestSniperDown);
    c.chestAASide        = IniFloat(ini, "AntiArmourModuleSide", c.chestAASide);
    c.chestAADown        = IniFloat(ini, "AntiArmourModuleDown", c.chestAADown);
    c.blasterBarrel      = IniBool (ini, "BlasterBarrelModule", c.blasterBarrel);
    c.chestBlSide        = IniFloat(ini, "BlasterModuleSide",   c.chestBlSide);
    c.chestBlDown        = IniFloat(ini, "BlasterModuleDown",   c.chestBlDown);
    c.chestSniperFwd     = IniFloat(ini, "SniperModuleForward", c.chestFwd);      // (one module's own, as "Place attachments"
    c.chestAAFwd         = IniFloat(ini, "AntiArmourModuleForward", c.chestFwd);  //  saves it; otherwise ModuleChestForward)
    c.chestBlFwd         = IniFloat(ini, "BlasterModuleForward", c.chestFwd);
    c.moduleRadius       = IniFloat(ini, "ModuleGrabRadius",    c.moduleRadius);
    c.attachStroke       = IniFloat(ini, "AttachStroke",        c.attachStroke);
    {
        struct { const char* k; char* v; } snd[] = { { "AttachSoundEngage", c.sndAttachEngage }, { "AttachSoundLock", c.sndAttachLock },
            { "AttachSoundRelease", c.sndAttachRelease } };
        for (auto& s : snd) { char def[96]; snprintf(def, sizeof(def), "%s", s.v); GetPrivateProfileStringA("VR", s.k, def, s.v, 96, ini); }
    }
    c.physicalGrenades   = IniBool (ini, "PhysicalGrenades",   c.physicalGrenades);
    c.grenadeArmTrigger  = IniBool (ini, "GrenadeArmWithTrigger", c.grenadeArmTrigger);
    c.grenadeCook        = IniBool (ini, "GrenadeCook",        c.grenadeCook);
    c.grenadeButton      = IniBool (ini, "GrenadeButton",      c.grenadeButton);
    c.grenadeThrowScale  = IniFloat(ini, "GrenadeThrowStrength", c.grenadeThrowScale);
    if (!(c.grenadeThrowScale >= 0.5f)) c.grenadeThrowScale = 0.5f; if (c.grenadeThrowScale > 5.0f) c.grenadeThrowScale = 5.0f;
    c.grenadeSide        = IniFloat(ini, "GrenadeChestSide",   c.grenadeSide);
    c.grenadeDown        = IniFloat(ini, "GrenadeChestDown",   c.grenadeDown);
    c.grenadeSpacing     = IniFloat(ini, "GrenadeSpacing",     c.grenadeSpacing);
    c.grenadeRadius      = IniFloat(ini, "GrenadeGrabRadius",  c.grenadeRadius);
    {
        struct { const char* k; char* v; } snd[] = { { "GrenadeSoundArm", c.sndGrenArm }, { "GrenadeSoundThrow", c.sndGrenThrow } };
        for (auto& s : snd) { char def[96]; snprintf(def, sizeof(def), "%s", s.v); GetPrivateProfileStringA("VR", s.k, def, s.v, 96, ini); }
    }
    c.scavGrab           = IniBool (ini, "ScavGrab",           c.scavGrab);
    c.scavDig            = IniBool (ini, "ScavDigging",        c.scavDig);
    c.scavDrillView      = IniBool (ini, "ScavCloseUp",        c.scavDrillView);
    c.scavVisorDist      = IniFloat(ini, "ScavVisorDistance",  c.scavVisorDist);
    if (!(c.scavVisorDist >= 0.03f && c.scavVisorDist <= 0.5f)) c.scavVisorDist = 0.17f;
    c.scavFaceDist       = IniFloat(ini, "ScavFaceDistance",   c.scavFaceDist);
    c.scavGrabRadius     = IniFloat(ini, "ScavGrabRadius",     c.scavGrabRadius);
    c.scavThrowSpeed     = IniFloat(ini, "ScavThrowSpeed",     c.scavThrowSpeed);
    c.scavThrowScale     = IniFloat(ini, "ScavThrowStrength",  c.scavThrowScale);
    if (!(c.scavFaceDist >= 0.0f && c.scavFaceDist <= 0.4f)) c.scavFaceDist = 0.12f;
    if (!(c.scavGrabRadius >= 0.05f && c.scavGrabRadius <= 0.6f)) c.scavGrabRadius = 0.25f;
    if (!(c.scavThrowSpeed >= 0.0f && c.scavThrowSpeed <= 10.0f)) c.scavThrowSpeed = 1.5f;
    if (!(c.scavThrowScale >= 0.1f && c.scavThrowScale <= 5.0f)) c.scavThrowScale = 2.0f;
    c.cullFov            = IniFloat(ini, "CullFOV",            c.cullFov);
    if (c.cullFov != 0.0f && (c.cullFov < 20.0f || c.cullFov > 170.0f)) c.cullFov = 85.0f;
    c.scope              = IniBool (ini, "SniperScope",        c.scope);
    c.sgPumpLock         = IniBool (ini, "ShotgunPumpLock",    c.sgPumpLock);
    c.flickerLights      = IniFloat(ini, "FlickerLights",      c.flickerLights);
    if (!(c.flickerLights >= 0.0f)) c.flickerLights = 0.0f; if (c.flickerLights > 100.0f) c.flickerLights = 100.0f;
    c.animatedGuns       = IniBool (ini, "AnimatedEliteBeam",  c.animatedGuns);
    c.scopeEyeDist       = IniFloat(ini, "ScopeEyeDistance",   c.scopeEyeDist);
    c.scopeField         = IniFloat(ini, "ScopeField",         c.scopeField);
    c.scopeZoom1         = IniFloat(ini, "ScopeZoom1",         c.scopeZoom1);
    c.scopeZoom2         = IniFloat(ini, "ScopeZoom2",         c.scopeZoom2);
    c.scopeReticle       = IniFloat(ini, "ScopeReticleSize",   c.scopeReticle);
    c.scopeRes           = IniInt  (ini, "ScopeResolution",    c.scopeRes);
    c.scopeEvery         = IniInt  (ini, "ScopeUpdate",        c.scopeEvery);
    if (c.scopeEyeDist < 0.05f || c.scopeEyeDist > 1.0f) c.scopeEyeDist = 0.30f;
    if (c.scopeField < 8.0f || c.scopeField > 40.0f) c.scopeField = 20.0f;
    if (c.scopeReticle < 0.25f || c.scopeReticle > 4.0f) c.scopeReticle = 1.0f;
    c.physicalMelee      = IniBool (ini, "PhysicalMelee",      c.physicalMelee);
    c.meleeSpeed         = IniFloat(ini, "MeleeSpeed",         c.meleeSpeed);
    c.meleeGunBash       = IniBool (ini, "MeleeGunBash",       c.meleeGunBash);
    c.meleeNeedsFist     = IniBool (ini, "MeleeNeedsFist",     c.meleeNeedsFist);
    c.meleeAssist        = IniBool (ini, "MeleeAssist",        c.meleeAssist);
    c.gunGripHand        = IniBool (ini, "GunGripHand",        c.gunGripHand);
    c.hgFwd              = IniFloat(ini, "HandGunFwd",         c.hgFwd);
    c.hgUp               = IniFloat(ini, "HandGunUp",          c.hgUp);
    c.hgSide             = IniFloat(ini, "HandGunSide",        c.hgSide);
    c.bodyBack           = IniFloat(ini, "BodyBack",           c.bodyBack);
    c.physicalCrouch     = IniBool (ini, "PhysicalCrouch",     c.physicalCrouch);
    c.crouchDepth        = IniFloat(ini, "CrouchDepth",        c.crouchDepth);
    if (c.crouchDepth < 0.15f) c.crouchDepth = 0.15f; if (c.crouchDepth > 1.0f) c.crouchDepth = 1.0f;
    c.neckDrop           = IniFloat(ini, "NeckDrop",           c.neckDrop);
    c.bodyCalSpan        = IniFloat(ini, "BodyCalSpan",        c.bodyCalSpan);
    c.bodyCalEye         = IniFloat(ini, "BodyCalEye",         c.bodyCalEye);
    c.realHeight         = IniBool (ini, "RealHeight",         c.realHeight);
    c.bodySkin           = IniInt  (ini, "BodySkin",           c.bodySkin);
    if (c.bodySkin < 0 || c.bodySkin > 5) c.bodySkin = 1;
    if (!(c.bodyCalSpan >= 0.8f && c.bodyCalSpan <= 2.4f)) c.bodyCalSpan = 0.0f;
    if (!(c.bodyCalEye >= 0.9f && c.bodyCalEye <= 2.4f)) c.bodyCalEye = 0.0f;
    c.bodyArms           = IniBool (ini, "BodyArms",           c.bodyArms);
    c.forearmsOnly       = IniBool (ini, "ForearmsOnly",       c.forearmsOnly);
    c.bodyGunGrip        = IniBool (ini, "BodyGunGrip",        c.bodyGunGrip);
    c.wristBack          = IniFloat(ini, "WristBack",          c.wristBack);
    c.thirdPersonMove    = IniBool (ini, "ThirdPersonMove",    c.thirdPersonMove);
    c.thirdPersonScale   = IniFloat(ini, "ThirdPersonScale",   c.thirdPersonScale);
    c.gunSize            = IniFloat(ini, "GunSize",            c.gunSize);
    if (!(c.gunSize >= 0.5f)) c.gunSize = 0.5f; if (c.gunSize > 2.0f) c.gunSize = 2.0f;
    c.supportUp          = IniFloat(ini, "SupportHandUp",      c.supportUp);
    c.supportSide        = IniFloat(ini, "SupportHandSide",    c.supportSide);
    c.handScale          = IniFloat(ini, "HandScale",          c.handScale);
    c.handOffsetFwd      = IniFloat(ini, "HandOffsetForward",  c.handOffsetFwd);
    c.handOffsetOut      = IniFloat(ini, "HandOffsetOut",      c.handOffsetOut);
    c.handOffsetUp       = IniFloat(ini, "HandOffsetUp",       c.handOffsetUp);
    c.handPitch          = IniFloat(ini, "HandPitch",          c.handPitch);
    c.handYaw            = IniFloat(ini, "HandYaw",            c.handYaw);
    c.handRoll           = IniFloat(ini, "HandRoll",           c.handRoll);
    c.keyFire            = IniInt  (ini, "KeyFire",            c.keyFire);
    c.keyAltFire         = IniInt  (ini, "KeyAltFire",         c.keyAltFire);
    c.keyJump            = IniInt  (ini, "KeyJump",            c.keyJump);
    c.keyReload          = IniInt  (ini, "KeyReload",          c.keyReload);
    c.keyGrenade         = IniInt  (ini, "KeyGrenade",         c.keyGrenade);
    c.keyUse             = IniInt  (ini, "KeyUse",             c.keyUse);
    c.keyMenu            = IniInt  (ini, "KeyMenu",            c.keyMenu);
    c.keyHeadlamp        = IniInt  (ini, "KeyHeadlamp",        c.keyHeadlamp);
    c.keyCrouch          = IniInt  (ini, "KeyCrouch",          c.keyCrouch);
    c.screenWidth        = IniFloat(ini, "ScreenWidth",        c.screenWidth);
    g_cfg = c;
    Log("Config: Enabled=%d Stereo=%d Positional=%d UseGamePitch=%d InvertRoll=%d WorldScale=%.2f IPDScale=%.2f ViewTrim=%.3f GameFOV=%.1f ForceFOV=%.1f",
        c.enabled, c.stereoMode, c.positionalTracking, c.useGamePitch, c.invertRoll, c.worldScale, c.ipdScale, c.viewTrim, c.gameFov, c.forceFov);
    Log("Config: MultiThreaded=%d GpuFrameSharing=%d%s LockToRefresh=%d ScreenPace=%d RenderScale=%.2f ExactProjection=%d", c.multiThread, c.gpuShare,
        c.gpuShareWait ? " (with CPU waits)" : "", c.lockToRefresh, c.screenPace, c.renderScale, c.exactProjection);
    if (fabsf(c.worldScale - 95.0f) > 1.0f)
        Log("Config: WARNING - Head & hand scale (WorldScale) is %.1f, not 95: your hands and the guns won't line up with your aim "
            "(\"Restore recommended view settings\" in the RCVR menu puts it back)", c.worldScale);
    if (c.weaponMenuKey == VK_OEM_MINUS) {      // the game binds - to ShrinkHUD out of the box: it would shrink the HUD too
        char userIni[MAX_PATH]; snprintf(userIni, sizeof(userIni), "%s", ini);
        char* sl = strrchr(userIni, '\\'); if (sl) sl[1] = 0;
        strncat(userIni, "user.ini", sizeof(userIni) - strlen(userIni) - 1);
        char b[64] = "";
        GetPrivateProfileStringA("Engine.Input", "Minus", "", b, sizeof(b), userIni);
        if (b[0] && _stricmp(b, "ShrinkHUD") == 0)            // (v158: set aside in the running game - bindings.cpp SpawnerKeyFree)
            Log("Weapon spawner key: the game has - bound to 'ShrinkHUD' (user.ini [Engine.Input] Minus=) - RCVR sets that "
                "aside in the game once it's running, so - opens the spawner and doesn't shrink the HUD");
        else if (b[0]) Log("Weapon spawner key: the game also has - bound to '%s' (user.ini [Engine.Input] Minus=) - it runs as "
                           "well when - opens the spawner: clear that binding, or set WeaponMenuKey in rcvr.ini to another key", b);
        else Log("Weapon spawner: the - key opens it (the game has nothing on that key)");
    }
}

// ============================================================ real d3d9
static bool LoadRealD3D9()
{
    if (g_realD3D) return true;
    char path[MAX_PATH];
    GetSystemDirectoryA(path, MAX_PATH);
    strcat(path, "\\d3d9.dll");
    g_realD3D = LoadLibraryA(path);
    if (!g_realD3D) { Log("FATAL: could not load %s", path); return false; }
    return true;
}

template <class T> static T RealProc(const char* name)
{
    return LoadRealD3D9() ? (T)GetProcAddress(g_realD3D, name) : nullptr;
}

// ============================================================ Direct3D 9Ex (GPU frame sharing)
bool        g_devEx = false;        // the game's device is a 9Ex one: managed resources are stood in for (rcvr_ex.h)
static HWND g_gameWnd = nullptr;    // the window the game draws into (the laser pointer puts the Windows cursor on it)
HWND RCVR_GameWindow() { return g_gameWnd; }
RcvrExStats g_rcvrEx = {};
RcvrVbb     g_rcvrVbb;              // Headset resolution: the picture the game draws into instead of its back buffer (rcvr_ex.h)
static IDirect3DDevice9* g_vbbDev = nullptr;   // the device it belongs to

// On a 9Ex device: the GPU texture is made first (so a failure shows here, as a managed one's would), and a
// system-memory texture to fill is handed out with the GPU one hanging off it; RCVR_TextureFilled swaps them.
HRESULT RCVR_MakeTexture(IDirect3DDevice9* dev, UINT w, UINT h, UINT levels, D3DFORMAT fmt, IDirect3DTexture9** out)
{
    *out = nullptr;
    if (!g_devEx) return dev->CreateTexture(w, h, levels, 0, fmt, D3DPOOL_MANAGED, out, nullptr);
    IDirect3DTexture9 *gpu = nullptr, *sys = nullptr;
    HRESULT hr = dev->CreateTexture(w, h, levels, 0, fmt, D3DPOOL_DEFAULT, &gpu, nullptr);
    if (FAILED(hr)) return hr;
    hr = dev->CreateTexture(w, h, gpu->GetLevelCount(), 0, fmt, D3DPOOL_SYSTEMMEM, &sys, nullptr);
    RcvrHold* hold = SUCCEEDED(hr) ? RcvrHold::ForTwin(gpu) : nullptr;
    bool ok = hold && RcvrAttach(sys, hold);
    if (hold) hold->Release();
    gpu->Release();                          // (the system-memory texture holds it now)
    if (!ok) { if (sys) sys->Release(); return FAILED(hr) ? hr : E_OUTOFMEMORY; }
    *out = sys;
    return D3D_OK;
}
void RCVR_TextureFilled(IDirect3DDevice9* dev, IDirect3DTexture9** tex)
{
    if (!g_devEx || !tex || !*tex) return;
    IDirect3DTexture9* sys = *tex;           // (filled in system memory: everything in it is new, so it all goes up)
    RcvrHold* h = RcvrHoldOf(sys);
    IDirect3DTexture9* gpu = h ? (IDirect3DTexture9*)h->twin : nullptr;
    if (!gpu) return;                        // (not one of ours)
    gpu->AddRef();
    if (FAILED(dev->UpdateTexture(sys, gpu))) {
        static int logs = 0;
        if (logs++ < 4) Log("GPU frame sharing: one of RCVR's own textures couldn't be uploaded to the GPU");
    }
    sys->Release();                          // (and with it the hold on the GPU texture)
    *tex = gpu;
}

// ============================================================ vtable hooks
static void* PatchVtable(void* obj, int index, void* hook)
{
    void** vt = *(void***)obj;
    if (vt[index] == hook) return nullptr;              // already patched
    void* orig = vt[index];
    DWORD old;
    VirtualProtect(&vt[index], sizeof(void*), PAGE_EXECUTE_READWRITE, &old);
    vt[index] = hook;
    VirtualProtect(&vt[index], sizeof(void*), old, &old);
    return orig;
}

typedef HRESULT (STDMETHODCALLTYPE* Present_t)(IDirect3DDevice9*, const RECT*, const RECT*, HWND, const RGNDATA*);
typedef HRESULT (STDMETHODCALLTYPE* Reset_t)(IDirect3DDevice9*, D3DPRESENT_PARAMETERS*);
typedef HRESULT (STDMETHODCALLTYPE* CreateDevice_t)(IDirect3D9*, UINT, D3DDEVTYPE, HWND, DWORD, D3DPRESENT_PARAMETERS*, IDirect3DDevice9**);

typedef HRESULT (STDMETHODCALLTYPE* SetTransform_t)(IDirect3DDevice9*, D3DTRANSFORMSTATETYPE, const D3DMATRIX*);
static SetTransform_t oSetTransform = nullptr;
// ---- pretransformed (XYZRHW) draws: HUD / 2D elements in screen pixels. They skip the projection
// matrix, so the per-eye remap is applied to their x/y here (on a copy of the vertices).
bool VR_RHWRemap(float c[4]);
typedef HRESULT (STDMETHODCALLTYPE* DrawPUP_t)(IDirect3DDevice9*, D3DPRIMITIVETYPE, UINT, const void*, UINT);
typedef HRESULT (STDMETHODCALLTYPE* DrawIPUP_t)(IDirect3DDevice9*, D3DPRIMITIVETYPE, UINT, UINT, UINT, const void*, D3DFORMAT, const void*, UINT);
typedef HRESULT (STDMETHODCALLTYPE* DrawP_t)(IDirect3DDevice9*, D3DPRIMITIVETYPE, UINT, UINT);
typedef HRESULT (STDMETHODCALLTYPE* DrawIP_t)(IDirect3DDevice9*, D3DPRIMITIVETYPE, INT, UINT, UINT, UINT, UINT);
static DrawPUP_t oDrawPUP = nullptr; static DrawIPUP_t oDrawIPUP = nullptr;
static DrawP_t oDrawP = nullptr; static DrawIP_t oDrawIP = nullptr;
static int g_rhwUP = 0, g_rhwVB = 0;

static UINT VertsFor(D3DPRIMITIVETYPE t, UINT n)
{
    switch (t) {
    case D3DPT_POINTLIST: return n; case D3DPT_LINELIST: return n * 2; case D3DPT_LINESTRIP: return n + 1;
    case D3DPT_TRIANGLELIST: return n * 3; case D3DPT_TRIANGLESTRIP: case D3DPT_TRIANGLEFAN: return n + 2;
    default: return 0;
    }
}
// What to do with a pretransformed draw: 0 = leave it alone, 1 = remap it per eye (HUD), 2 = skip it.
// Frame effects (shield hits, healing, screen shake ripples...) copy the frame into a render-target texture and
// draw it back as a grid of small tiles; those tiles are not HUD, and remapped they collapsed into a square in
// the middle of the view (black when the copy was empty). Off-screen passes are left alone; the screen-copy
// draws onto the screen are skipped in VR.
static int RhwMode(IDirect3DDevice9* dev, float c[4], float& vx, float& vy, float& vw, float& vh)
{
    if (!VR_RHWRemap(c)) return 0;
    DWORD fvf = 0;
    IDirect3DVertexShader9* vs = nullptr;
    if (FAILED(dev->GetFVF(&fvf)) || (fvf & D3DFVF_POSITION_MASK) != D3DFVF_XYZRHW) return 0;
    if (SUCCEEDED(dev->GetVertexShader(&vs)) && vs) { vs->Release(); return 0; }
    // drawing into something other than the back buffer: an effect's own pass
    IDirect3DSurface9* rt = nullptr; IDirect3DSurface9* bb = nullptr;
    bool toScreen = true;
    if (SUCCEEDED(dev->GetRenderTarget(0, &rt)) && rt) {
        if (SUCCEEDED(dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb)) && bb) { toScreen = rt == bb; bb->Release(); }
        rt->Release();
    }
    static int logOff = 0, logFx = 0;
    if (!toScreen) { if (logOff < 1) { ++logOff; Log("Frame effect pass (off-screen) seen - left untouched in VR"); } return 0; }
    // textured with a render target = a copy of the frame being drawn back over the screen
    IDirect3DBaseTexture9* bt = nullptr;
    if (SUCCEEDED(dev->GetTexture(0, &bt)) && bt) {
        bool isRT = false; UINT tw = 0, th = 0;
        IDirect3DTexture9* t2 = nullptr;
        if (SUCCEEDED(bt->QueryInterface(__uuidof(IDirect3DTexture9), (void**)&t2)) && t2) {
            D3DSURFACE_DESC d; if (SUCCEEDED(t2->GetLevelDesc(0, &d))) { isRT = (d.Usage & D3DUSAGE_RENDERTARGET) != 0; tw = d.Width; th = d.Height; }
            t2->Release();
        }
        bt->Release();
        if (isRT && g_cfg.hideFrameFx) {
            if (logFx < 3) { ++logFx; Log("Frame effect (screen copy %ux%u drawn back over the view) skipped in VR - this was the black square", tw, th); }
            return 2;
        }
        if (isRT) return 0;                     // effects allowed: draw them as the game does, not as HUD
    }
    D3DVIEWPORT9 vp; if (FAILED(dev->GetViewport(&vp)) || !vp.Width || !vp.Height) return 0;
    vx = (float)vp.X; vy = (float)vp.Y; vw = (float)vp.Width; vh = (float)vp.Height;
    return 1;
}
static void RemapVerts(uint8_t* v, UINT count, UINT stride, const float c[4], float vx, float vy, float vw, float vh)
{
    // full-screen quads (screen copies, fades, visor effects) are already in eye space: leave them
    float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f;
    uint8_t* q = v;
    for (UINT i = 0; i < count; ++i, q += stride) {
        float* p = (float*)q;
        if (p[0] < x0) x0 = p[0]; if (p[0] > x1) x1 = p[0]; if (p[1] < y0) y0 = p[1]; if (p[1] > y1) y1 = p[1];
    }
    if (x0 <= vx + 2 && x1 >= vx + vw - 2 && y0 <= vy + 2 && y1 >= vy + vh - 2) return;
    for (UINT i = 0; i < count; ++i, v += stride) {
        float* p = (float*)v;
        float nx = ((p[0] - vx) / vw) * 2.0f - 1.0f, ny = 1.0f - ((p[1] - vy) / vh) * 2.0f;
        nx = c[0] * nx + c[2]; ny = c[1] * ny + c[3];
        p[0] = vx + (nx + 1.0f) * 0.5f * vw; p[1] = vy + (1.0f - ny) * 0.5f * vh;
    }
}
static uint8_t* TempBuf(size_t n)
{
    static uint8_t* buf = nullptr; static size_t cap = 0;
    if (n > cap) { free(buf); cap = n * 2; buf = (uint8_t*)malloc(cap); if (!buf) cap = 0; }   // out of memory: callers skip
    return buf;
}
// ---- the first-person model of a gun drawn in your hand (the elite beam): its arms and hands are left out. While
// that model (or, to learn its textures, another one) is drawn, every draw is noted - triangle count and the texture
// on stage 0 - and draws can be left out: all of them, those of one triangle count, or those using one texture.
static int      g_watch = 0, g_watchTris = 0, g_watchHits = 0, g_watchDraws = 0;
static void*    g_watchTex = nullptr;
static DrawSeen g_watchSeen[24];
static bool     g_capValid = false;     // lights noted from the third-person model (below)
static int      g_gunLights = -1;
void RCVR_WatchDraws(int mode, int tris, void* tex) { g_watch = mode; g_watchTris = tris; g_watchTex = tex; g_watchHits = 0; g_watchDraws = 0; }
int  RCVR_WatchDrawsEnd(DrawSeen* seen, int maxSeen, int* left)
{
    int n = g_watchDraws < 24 ? g_watchDraws : 24;
    if (seen) for (int i = 0; i < n && i < maxSeen; ++i) seen[i] = g_watchSeen[i];
    if (left) *left = g_watchHits;
    if (g_watch == 2 || g_watch == 3) g_capValid = false;     // each draw of the gun needs lights captured for it
    g_watch = 0;
    return n;
}
// Lighting for the first-person gun: the third-person model drawn (hidden) at the same place just before gives the
// lights the engine picks for a gun there; the first-person model's draws get those (fixed-function) lights, and the
// device's own are put back right after each draw.
struct LightSet { BOOL en[8]; BOOL have[8]; D3DLIGHT9 l[8]; DWORD ambient, lighting, normalize, blend, iblend; bool vs; float worldScale; };
static LightSet g_capLights;
static int      g_lightLogs = 0;
static void ReadLights(IDirect3DDevice9* dev, LightSet& s)
{
    memset(&s, 0, sizeof(s));
    dev->GetRenderState(D3DRS_LIGHTING, &s.lighting);
    dev->GetRenderState(D3DRS_AMBIENT, &s.ambient);
    dev->GetRenderState(D3DRS_NORMALIZENORMALS, &s.normalize);
    dev->GetRenderState(D3DRS_VERTEXBLEND, &s.blend);
    dev->GetRenderState(D3DRS_INDEXEDVERTEXBLENDENABLE, &s.iblend);
    IDirect3DVertexShader9* vs = nullptr;
    if (SUCCEEDED(dev->GetVertexShader(&vs)) && vs) { s.vs = true; vs->Release(); }
    D3DMATRIX w;
    if (SUCCEEDED(dev->GetTransform(D3DTS_WORLD, &w))) s.worldScale = sqrtf(w._11 * w._11 + w._12 * w._12 + w._13 * w._13);
    for (int i = 0; i < 8; ++i) {
        s.have[i] = SUCCEEDED(dev->GetLight(i, &s.l[i]));
        if (FAILED(dev->GetLightEnable(i, &s.en[i]))) s.en[i] = FALSE;
        if (!s.have[i]) s.en[i] = FALSE;
    }
}
static void WriteLights(IDirect3DDevice9* dev, const LightSet& s)
{
    dev->SetRenderState(D3DRS_AMBIENT, s.ambient);
    for (int i = 0; i < 8; ++i) {
        if (s.have[i]) dev->SetLight(i, &s.l[i]);
        dev->LightEnable(i, s.en[i]);
    }
}
static void LogLights(const char* what, const LightSet& s)
{
    int n = 0; for (int i = 0; i < 8; ++i) if (s.en[i]) ++n;
    Log("Animated gun lighting - %s: lighting %s, %s, ambient %08lX, %d lights, normalize normals %lu, vertex blend %lu/%lu, world scale %.3f",
        what, s.lighting ? "on" : "OFF", s.vs ? "VERTEX SHADER" : "fixed function", s.ambient, n, s.normalize, s.blend, s.iblend, s.worldScale);
    for (int i = 0; i < 8; ++i) {
        if (!s.en[i]) continue;
        const D3DLIGHT9& l = s.l[i];
        Log("    light %d: type %d, diffuse %.2f %.2f %.2f, ambient %.2f %.2f %.2f, at %.0f %.0f %.0f, dir %.2f %.2f %.2f, range %.0f, atten %.3f %.4f %.6f",
            i, (int)l.Type, l.Diffuse.r, l.Diffuse.g, l.Diffuse.b, l.Ambient.r, l.Ambient.g, l.Ambient.b, l.Position.x, l.Position.y, l.Position.z,
            l.Direction.x, l.Direction.y, l.Direction.z, l.Range, l.Attenuation0, l.Attenuation1, l.Attenuation2);
    }
}
static void CaptureLights(IDirect3DDevice9* dev)
{
    ReadLights(dev, g_capLights);
    g_capValid = true;
}
// Before one of the first-person gun's draws: give it the captured lights (false: left as it is).
static bool LightsIn(IDirect3DDevice9* dev, LightSet& saved)
{
    if ((g_watch != 2 && g_watch != 3) || !g_capValid) return false;
    ReadLights(dev, saved);
    if (g_lightLogs < 2) { ++g_lightLogs; LogLights("third-person model", g_capLights); LogLights("first-person model", saved); }
    if (g_capLights.vs || saved.vs || !saved.lighting || !g_capLights.lighting) { g_gunLights = 0; return false; }
    WriteLights(dev, g_capLights);
    g_gunLights = 1;
    return true;
}
// 1: the first-person gun's last draw got the third-person model's lights; 0: it couldn't (shader-lit); -1: not yet
int RCVR_GunLightsCopied() { return g_gunLights; }
static bool SkipThisDraw(IDirect3DDevice9* dev, UINT n, UINT numV)
{
    if (!g_watch) return false;
    DWORD fvf = 0;
    if (SUCCEEDED(dev->GetFVF(&fvf)) && (fvf & D3DFVF_POSITION_MASK) == D3DFVF_XYZRHW) return false;   // HUD, not the model
    void* tex = nullptr;
    IDirect3DBaseTexture9* bt = nullptr;
    if (SUCCEEDED(dev->GetTexture(0, &bt)) && bt) { tex = bt; bt->Release(); }
    if (g_watch == 4) CaptureLights(dev);
    bool skip = g_watch == 1 || g_watch == 4 || (g_watch == 2 && (int)n == g_watchTris) || (g_watch == 3 && tex && tex == g_watchTex);
    if (g_watchDraws < 24) { DrawSeen& d = g_watchSeen[g_watchDraws]; d.n = n; d.numV = numV; d.tex = tex; d.left = skip; }
    ++g_watchDraws;
    if (skip) ++g_watchHits;
    return skip;
}
static HRESULT STDMETHODCALLTYPE DrawPUP_Body(IDirect3DDevice9* dev, D3DPRIMITIVETYPE t, UINT n, const void* data, UINT stride)
{
    float c[4], vx, vy, vw, vh; UINT nv = VertsFor(t, n);
    int mode = RhwMode(dev, c, vx, vy, vw, vh);
    if (mode == 2) return D3D_OK;
    if (data && nv && stride >= 8 && mode == 1) {
        uint8_t* b = TempBuf((size_t)nv * stride);
        if (b) { memcpy(b, data, (size_t)nv * stride); RemapVerts(b, nv, stride, c, vx, vy, vw, vh); ++g_rhwUP; return oDrawPUP(dev, t, n, b, stride); }
    }
    return oDrawPUP(dev, t, n, data, stride);
}
static HRESULT STDMETHODCALLTYPE hkDrawPUP(IDirect3DDevice9* dev, D3DPRIMITIVETYPE t, UINT n, const void* data, UINT stride)
{
    if (!g_watch) return DrawPUP_Body(dev, t, n, data, stride);
    if (SkipThisDraw(dev, n, VertsFor(t, n))) return D3D_OK;
    LightSet saved; bool sw = LightsIn(dev, saved);
    HRESULT hr = DrawPUP_Body(dev, t, n, data, stride);
    if (sw) WriteLights(dev, saved);
    return hr;
}
static HRESULT STDMETHODCALLTYPE DrawIPUP_Body(IDirect3DDevice9* dev, D3DPRIMITIVETYPE t, UINT minIdx, UINT numV, UINT n,
                                            const void* idx, D3DFORMAT fmt, const void* data, UINT stride)
{
    float c[4], vx, vy, vw, vh;
    int mode = RhwMode(dev, c, vx, vy, vw, vh);
    if (mode == 2) return D3D_OK;
    if (data && numV && stride >= 8 && mode == 1) {
        size_t bytes = (size_t)(minIdx + numV) * stride;
        uint8_t* b = TempBuf(bytes);
        if (b) { memcpy(b, data, bytes); RemapVerts(b + (size_t)minIdx * stride, numV, stride, c, vx, vy, vw, vh); ++g_rhwUP;
                 return oDrawIPUP(dev, t, minIdx, numV, n, idx, fmt, b, stride); }
    }
    return oDrawIPUP(dev, t, minIdx, numV, n, idx, fmt, data, stride);
}
static HRESULT STDMETHODCALLTYPE hkDrawIPUP(IDirect3DDevice9* dev, D3DPRIMITIVETYPE t, UINT minIdx, UINT numV, UINT n,
                                            const void* idx, D3DFORMAT fmt, const void* data, UINT stride)
{
    if (!g_watch) return DrawIPUP_Body(dev, t, minIdx, numV, n, idx, fmt, data, stride);
    if (SkipThisDraw(dev, n, numV)) return D3D_OK;
    LightSet saved; bool sw = LightsIn(dev, saved);
    HRESULT hr = DrawIPUP_Body(dev, t, minIdx, numV, n, idx, fmt, data, stride);
    if (sw) WriteLights(dev, saved);
    return hr;
}
// Read part of one of the game's vertex / index buffers. A buffer standing in for a managed one on a 9Ex device (GPU
// frame sharing) is read from its memory copy - the GPU buffer itself may not be readable. `locked`: unlock it after.
template <class B> static bool ReadBuffer(B* buf, UINT off, UINT size, void** p, bool& locked)
{
    locked = false; *p = nullptr;
    RcvrHold* h = g_devEx ? RcvrHoldOf(buf) : nullptr;
    if (h && h->mem) {
        if (off > h->size || size > h->size - off) return false;
        *p = h->mem + off;
        return true;
    }
    if (FAILED(buf->Lock(off, size, p, D3DLOCK_READONLY)) || !*p) return false;
    locked = true;
    return true;
}
// Vertex-buffer XYZRHW draws (how this game draws its HUD): read the vertices back from the
// buffer, remap a copy and draw that with the *UP call, then restore the stream/index state.
static HRESULT DrawRHWFromBuffers(IDirect3DDevice9* dev, D3DPRIMITIVETYPE t, INT base, UINT minV, UINT numV,
                                  bool indexed, UINT startIdx, UINT n, const float c[4], float vx, float vy, float vw, float vh, bool& done)
{
    done = false;
    IDirect3DVertexBuffer9* vb = nullptr; UINT off = 0, stride = 0;
    if (FAILED(dev->GetStreamSource(0, &vb, &off, &stride)) || !vb || stride < 8) { if (vb) vb->Release(); return D3D_OK; }
    IDirect3DIndexBuffer9* ib = nullptr;
    if (indexed && (FAILED(dev->GetIndices(&ib)) || !ib)) { vb->Release(); return D3D_OK; }
    UINT firstV = indexed ? (UINT)(base + (INT)minV) : (UINT)base;     // DrawPrimitive: base = StartVertex
    UINT countV = indexed ? numV : VertsFor(t, n);
    HRESULT hr = D3D_OK;
    void* vp = nullptr; bool vLocked = false;
    if (countV && ReadBuffer(vb, off + firstV * stride, countV * stride, &vp, vLocked)) {
        uint8_t* verts = TempBuf((size_t)countV * stride);
        if (!verts) { if (vLocked) vb->Unlock(); vb->Release(); if (ib) ib->Release(); return D3D_OK; }
        memcpy(verts, vp, (size_t)countV * stride);
        if (vLocked) vb->Unlock();
        RemapVerts(verts, countV, stride, c, vx, vy, vw, vh);
        if (!indexed) {
            hr = oDrawPUP(dev, t, n, verts, stride); done = true;
        } else {
            D3DINDEXBUFFER_DESC id; ib->GetDesc(&id);
            UINT isz = id.Format == D3DFMT_INDEX32 ? 4 : 2, ni = VertsFor(t, n);
            void* ip = nullptr; bool iLocked = false;
            if (ni && ReadBuffer(ib, startIdx * isz, ni * isz, &ip, iLocked)) {
                static uint8_t* ibuf = nullptr; static size_t icap = 0;
                if (ni * isz > icap) { free(ibuf); icap = ni * isz * 2; ibuf = (uint8_t*)malloc(icap); if (!ibuf) icap = 0; }
                if (!ibuf) { if (iLocked) ib->Unlock(); vb->Release(); ib->Release(); return D3D_OK; }
                memcpy(ibuf, ip, ni * isz);
                if (iLocked) ib->Unlock();
                // indices are relative to `base`; our copy starts at base + minV
                if (isz == 2) { uint16_t* q = (uint16_t*)ibuf; for (UINT i = 0; i < ni; ++i) q[i] = (uint16_t)(q[i] - minV); }
                else          { uint32_t* q = (uint32_t*)ibuf; for (UINT i = 0; i < ni; ++i) q[i] -= minV; }
                hr = oDrawIPUP(dev, t, 0, countV, n, ibuf, id.Format, verts, stride); done = true;
            }
        }
        if (done) { dev->SetStreamSource(0, vb, off, stride); if (ib) dev->SetIndices(ib); }   // *UP calls clear them
    }
    if (ib) ib->Release();
    vb->Release();
    return hr;
}
// ---- Headset resolution (rcvr_ex.h): one of the game's screen-pixel (pretransformed) draws into the bigger picture,
// drawn again with its positions in the picture's pixels. Called by d3d8to9 for the game's draws only - RCVR's own are
// in the picture's pixels already. Drawn from memory (*UP), so it goes on through the hooks above as the HUD's draws do.
static uint8_t* VbbBuf(int which, size_t n)          // (its own buffers: the HUD's redraw above uses TempBuf on the copy)
{
    static uint8_t* buf[2] = {}; static size_t cap[2] = {};
    if (n > cap[which]) { free(buf[which]); cap[which] = n * 2; buf[which] = (uint8_t*)malloc(cap[which]); if (!buf[which]) cap[which] = 0; }
    return buf[which];
}
static void VbbScaleVerts(uint8_t* v, UINT count, UINT stride)
{
    for (UINT i = 0; i < count; ++i, v += stride) { float* p = (float*)v; p[0] = RcvrVbbX(p[0]); p[1] = RcvrVbbY(p[1]); }
}
bool RcvrVbbDraw(IDirect3DDevice9* dev, int kind, D3DPRIMITIVETYPE t, INT base, UINT minV, UINT numV, UINT start, UINT n,
                 const void* idx, D3DFORMAT idxFmt, const void* verts, UINT stride, HRESULT* hr)
{
    if (!g_rcvrVbb.bb || dev != g_vbbDev || !hr) return false;
    DWORD fvf = 0;
    if (FAILED(dev->GetFVF(&fvf)) || (fvf & D3DFVF_POSITION_MASK) != D3DFVF_XYZRHW) return false;
    IDirect3DVertexShader9* vs = nullptr;
    if (SUCCEEDED(dev->GetVertexShader(&vs)) && vs) { vs->Release(); return false; }
    if (!RcvrVbbIsTarget(dev)) return false;                 // (an effect's own pass into a texture: as the game draws it)
    if (kind >= 2) {                                         // from the game's memory
        UINT count = kind == 2 ? VertsFor(t, n) : minV + numV;
        if (!count || !verts || stride < 16) return false;
        uint8_t* c = VbbBuf(0, (size_t)count * stride);
        if (!c) return false;
        memcpy(c, verts, (size_t)count * stride);
        VbbScaleVerts(c, count, stride);
        *hr = kind == 2 ? dev->DrawPrimitiveUP(t, n, c, stride) : dev->DrawIndexedPrimitiveUP(t, minV, numV, n, idx, idxFmt, c, stride);
        return true;
    }
    // from the game's vertex (and index) buffer: read back, scaled, drawn from memory - then its buffers are put back
    // (a draw from memory takes them off the device)
    IDirect3DVertexBuffer9* vb = nullptr; UINT off = 0, vstride = 0;
    if (FAILED(dev->GetStreamSource(0, &vb, &off, &vstride)) || !vb || vstride < 16) { if (vb) vb->Release(); return false; }
    IDirect3DIndexBuffer9* ib = nullptr;
    if (kind == 1 && (FAILED(dev->GetIndices(&ib)) || !ib)) { vb->Release(); return false; }
    bool done = false;
    const UINT firstV = kind == 1 ? (UINT)(base + (INT)minV) : start;
    const UINT countV = kind == 1 ? numV : VertsFor(t, n);
    void* vp = nullptr; bool vLocked = false;
    if (countV && ReadBuffer(vb, off + firstV * vstride, countV * vstride, &vp, vLocked)) {
        uint8_t* c = VbbBuf(0, (size_t)countV * vstride);
        if (c) { memcpy(c, vp, (size_t)countV * vstride); VbbScaleVerts(c, countV, vstride); }
        if (vLocked) vb->Unlock();
        if (c && kind == 0) { *hr = dev->DrawPrimitiveUP(t, n, c, vstride); done = true; }
        else if (c) {
            D3DINDEXBUFFER_DESC id = {}; ib->GetDesc(&id);
            const UINT isz = id.Format == D3DFMT_INDEX32 ? 4 : 2, ni = VertsFor(t, n);
            void* ip = nullptr; bool iLocked = false;
            if (ni && ReadBuffer(ib, start * isz, ni * isz, &ip, iLocked)) {
                uint8_t* q = VbbBuf(1, (size_t)ni * isz);
                if (q) {                                     // (indices count from base + minV in the copy)
                    memcpy(q, ip, (size_t)ni * isz);
                    if (isz == 2) { uint16_t* a = (uint16_t*)q; for (UINT i = 0; i < ni; ++i) a[i] = (uint16_t)(a[i] - minV); }
                    else          { uint32_t* a = (uint32_t*)q; for (UINT i = 0; i < ni; ++i) a[i] -= minV; }
                }
                if (iLocked) ib->Unlock();
                if (q) { *hr = dev->DrawIndexedPrimitiveUP(t, 0, countV, n, q, id.Format, c, vstride); done = true; }
            }
        }
    }
    if (done) { dev->SetStreamSource(0, vb, off, vstride); if (ib) dev->SetIndices(ib); }
    else {
        static int logs = 0;
        if (logs < 3) { ++logs; Log("Headset resolution: a screen-pixel draw from the game's buffers couldn't be read back - drawn at the game's size"); }
    }
    if (ib) ib->Release();
    vb->Release();
    return done;
}

static bool ModuleOnlyDraw();                 // (below) drawing one attachment module on its own
static HRESULT STDMETHODCALLTYPE DrawP_Body(IDirect3DDevice9* dev, D3DPRIMITIVETYPE t, UINT start, UINT n)
{
    if (ModuleOnlyDraw()) return D3D_OK;
    float c[4], vx, vy, vw, vh;
    int mode = RhwMode(dev, c, vx, vy, vw, vh);
    if (mode == 2) return D3D_OK;
    if (mode == 1) {
        bool done; HRESULT hr = DrawRHWFromBuffers(dev, t, (INT)start, 0, 0, false, 0, n, c, vx, vy, vw, vh, done);
        if (done) { ++g_rhwUP; return hr; }
        ++g_rhwVB;
    }
    return oDrawP(dev, t, start, n);
}
static HRESULT STDMETHODCALLTYPE hkDrawP(IDirect3DDevice9* dev, D3DPRIMITIVETYPE t, UINT start, UINT n)
{
    if (!g_watch) return DrawP_Body(dev, t, start, n);
    if (SkipThisDraw(dev, n, VertsFor(t, n))) return D3D_OK;
    LightSet saved; bool sw = LightsIn(dev, saved);
    HRESULT hr = DrawP_Body(dev, t, start, n);
    if (sw) WriteLights(dev, saved);
    return hr;
}
// ---- physical reload: while the power cell is out of the DC-17m, the gun model's own (built-in) cell is
// left out of its draw. The model is drawn from a vertex + index buffer; the cell is the set of connected
// pieces sitting in the cell's box on the gun's left side (model space). The draw is repeated with an index
// buffer of everything else (built once per mesh section from the game's buffers, then reused).
// The same machinery draws just one part of a model: the attachment module of the DC-17m sniper / anti-armour
// models (physical attachments), whose pieces are recognised by their vertex positions (read from the game's own
// models as it starts: art.cpp's gun parts - until then, and if they can't be read, the guns stay whole) - and
// the blaster model in two parts: its barrel alone, or the bare DC-17 core without it - the Trandoshan SMG's
// latch alone, or the SMG without its clip (and latch) - the Trandoshan shotgun in parts: its pump slide, its
// barrel assembly (which rolls over to load it) and its receiver - and the concussion rifle in parts: its cell, its
// grip (which stays in your hand) and its body (which breaks open, down off the grip, to load it) - and the Wookiee
// bowcaster without the magazine bar in the channel on top of it, or that bar alone - and the Wookiee rocket launcher
// without its revolving drum, or the drum's frame alone, or one of its rockets alone, or the whole drum.
bool RCVR_ModdedAssetCompat() { return g_cfg.moddedAssetCompat; }
static bool PartsReady() { return (Art_Ready() & ART_PARTS) != 0; }
static bool PartMade(int part) { return PartsReady() && (g_art.part[part].n > 0 || g_art.part[part].boxOnly); }   // (v165: each part on its own)
static int  g_hideMag = 0;                 // filter for the next draws: 0 none, 1 no cell, 2 sniper module only, 3 anti-armour module only,
                                           // 4 no heavy repeater (TrandoshanRifle) magazine, 5 the blaster barrel only,
                                           // 6 the blaster model without its barrel (the bare core), 7 the bare core without its cell,
                                           // 8 the SMG without its clip and latch, 10 the SMG's latch only, 11 the SMG without its clip,
                                           // 14 the shotgun without its slide (and the shells painted in its window), 15 its slide
                                           // only, 16 its receiver only (no slide, no barrel assembly), 17 its barrel assembly only,
                                           // 18 the concussion rifle without its cell, 19 its grip alone, 20 its body alone, 21 its
                                           // cell alone, 22 the bowcaster without its magazine bar, 23 that bar alone, 24 the
                                           // rocket launcher without its drum, 25 the drum's frame alone (no rockets), 26 the
                                           // rocket in its bottom tube alone, 27 the whole drum (frame and rockets),
                                           // 28 the DC-17m blaster without its charging handle, 29 without charging handle AND cell,
                                           // 30 the DC-17m blaster's charging handle alone
static bool MagMode(int mode) { return mode == 1 || mode == 4 || mode == 6 || mode == 7 || mode == 8 || mode == 11 || mode == 14 || mode == 16 ||
                                       mode == 18 || mode == 19 || mode == 22 || mode == 24 || mode == 28 || mode == 29; }   // a filter
                                                                                             // that leaves something out (2 / 3 / 5 / 10
                                                                                             // draw a part alone)
static int  g_hideMagDraws = 0;
void RCVR_SetMeshFilter(int mode)
{
    static int logged = 0;
    if (!mode && MagMode(g_hideMag) && g_hideMagDraws == 0 && logged < 2) { ++logged; Log("Physical reload: no mesh draws inside the gun's draw call - its own cell can't be left out"); }
    if (mode && mode != g_hideMag) g_hideMagDraws = 0;
    g_hideMag = mode;
}
void RCVR_SetHideMag(bool on) { RCVR_SetMeshFilter(on ? 1 : 0); }
static bool ModuleOnlyDraw() { return g_hideMag == 2 || g_hideMag == 3 || g_hideMag == 5 || g_hideMag == 10 || g_hideMag == 15 || g_hideMag == 17 ||
                                      g_hideMag == 20 || g_hideMag == 21 || g_hideMag == 23 || g_hideMag == 25 || g_hideMag == 26 || g_hideMag == 27 ||
                                      g_hideMag == 30; }
struct MagFilt { IDirect3DIndexBuffer9* src; IDirect3DVertexBuffer9* vb; INT base; UINT minV, numV, si, n; int mode; IDirect3DIndexBuffer9* ib; UINT keep; bool none, whole; };
static const int kMagFiltN = 96;           // (the gun, three modules on your chest, cells, magazines: each part of each model, per filter)
static MagFilt g_magFilt[kMagFiltN];
static int     g_numMagFilt = 0, g_magFiltNext = 0;
static IDirect3DDevice9* g_magFiltDev = nullptr;
void RCVR_ClearMagFilter()
{
    for (int i = 0; i < kMagFiltN; ++i) { if (g_magFilt[i].ib) g_magFilt[i].ib->Release(); g_magFilt[i].ib = nullptr; }
    g_numMagFilt = 0; g_magFiltNext = 0;
}
static bool MagPiece(int mode, const float lo[3], const float hi[3])
{
    if (mode == 4) {
        // the heavy repeater's box magazine under the gun (TrandoshanRifle model space, either y sign): every piece
        // of it reaches down to its bottom at -42.5, which nothing else of the gun near there does
        return lo[0] >= 5.5f && hi[0] <= 17.5f && lo[1] >= -12.8f && hi[1] <= 12.8f && lo[2] >= -43.5f && hi[2] <= -21.0f && lo[2] < -38.0f;
    }
    if (mode != 1) return false;
    // the cell's box in the gun model (DC-17m blaster / sniper), either side; it must reach well out of the body
    if (lo[0] < 6.0f || hi[0] > 14.5f || lo[2] < 3.5f || hi[2] > 8.5f) return false;
    if (lo[1] >= -15.5f && hi[1] <= -1.5f && lo[1] < -5.0f) return true;
    if (lo[1] >= 1.5f && hi[1] <= 15.5f && hi[1] > 5.0f) return true;
    return false;
}
// A vertex of a model part: the sniper's module (list 2), the anti-armour's (3), one of the blaster barrel's own (5),
// the SMG's clip (12) or its latch (13).
enum { PL_SNIPER = 2, PL_AA = 3, PL_BARREL = 5, PL_SMGCLIP = 12, PL_SMGLATCH = 13, PL_SGSLIDE = 14, PL_SGSHELLS = 15, PL_CCCELL = 16, PL_CCGRIP = 17,
       PL_BCSHELL = 18, PL_RLDRUM = 19, PL_RLROCKETS = 20, PL_RLROCKA = 21 };
static bool ModulePoint(int list, const float* p)
{
    int part;
    switch (list) {
    case PL_SNIPER:   part = PART_SNIPER;    break;
    case PL_AA:       part = PART_AA;        break;
    case PL_SMGCLIP:  part = PART_SMGCLIP;   break;
    case PL_SMGLATCH: part = PART_SMGLATCH;  break;
    case PL_SGSLIDE:  part = PART_SGSLIDE;   break;
    case PL_SGSHELLS: part = PART_SGSHELLS;  break;
    case PL_CCCELL:   part = PART_CCCELL;    break;
    case PL_CCGRIP:   part = PART_CCGRIP;    break;
    case PL_BCSHELL:  part = PART_BCSHELL;   break;
    case PL_RLDRUM:   part = PART_RLDRUM;    break;
    case PL_RLROCKETS:part = PART_RLROCKETS; break;
    case PL_RLROCKA:  part = PART_RLROCKA;   break;
    default:          part = PART_BARREL;    break;
    }
    if (!PartsReady()) return false;
    const PartPts& pp = g_art.part[part];
    const float (*pt)[3] = pp.p; int n = pp.n; const float* b = pp.box;
    if (!pt || n <= 0) return false;
    const float e = 0.03f;
    if (p[0] < b[0] - e || p[0] > b[3] + e || p[1] < b[1] - e || p[1] > b[4] + e || p[2] < b[2] - e || p[2] > b[5] + e) return false;
    for (int i = 0; i < n; ++i)
        if (fabsf(pt[i][0] - p[0]) < e && fabsf(pt[i][1] - p[1]) < e && fabsf(pt[i][2] - p[2]) < e) return true;
    return false;
}
static bool g_magFiltOff = false;          // the gun's buffers change every frame: give up (the built-in cell stays)
// The blaster barrel can be told apart from the core in the game's model (physical attachments): not once a barrel
// filter (5 - 7) couldn't sort a draw's pieces, nor if the first few barrel filters never found any barrel at all
// (another blaster model) - then the barrel simply stays part of the gun (motion.cpp).
static bool g_barrelCutBad = false, g_barrelSorted = false;
static int  g_barrelBuilds = 0, g_barrelFound = 0;
bool RCVR_BarrelCutOK() { return !g_magFiltOff && !g_barrelCutBad && PartMade(PART_BARREL); }
// ...and for the DC-17m blaster's left-side charging handle (filters 28, 29, 30).
static bool g_blHandleCutBad = false;
static int  g_blHandleBuilds = 0, g_blHandleFound = 0;
static bool IsBlHandleMode(int mode) { return mode >= 28 && mode <= 30; }
bool RCVR_BlHandleCutOK() { return !g_magFiltOff && !g_blHandleCutBad && PartsReady() && g_art.part[PART_BLHANDLE].boxOnly; }
// The same for the Trandoshan SMG's clip and latch (filters 8, 10, 11): when they can't be cut out, the SMG is drawn
// whole, its clip and latch where the model has them (motion.cpp then draws neither apart). Its model is one draw (one
// material), so each build sees all of it: the first two builds that sort its pieces settle it.
static bool g_smgCutBad = false;
static int  g_smgBuilds = 0, g_smgFound = 0;
static bool IsSmgMode(int mode) { return mode == 8 || mode == 10 || mode == 11; }
bool RCVR_SmgCutOK() { return !g_magFiltOff && !g_smgCutBad && PartMade(PART_SMGCLIP) && PartMade(PART_SMGLATCH); }
// ...and for the Trandoshan shotgun's slide and barrel assembly (filters 14 - 17): one draw too, settled the same way.
static bool g_sgCutBad = false;
static int  g_sgBuilds = 0, g_sgFound = 0;
static bool IsSgMode(int mode) { return mode >= 14 && mode <= 17; }
bool RCVR_SgCutOK() { return !g_magFiltOff && !g_sgCutBad && PartMade(PART_SGSLIDE) && PartMade(PART_SGSHELLS); }
// ...and the concussion rifle's cell, grip and body (filters 18 - 21).
static bool g_ccCutBad = false;
static int  g_ccBuilds = 0, g_ccFound = 0;
static bool IsCcMode(int mode) { return mode >= 18 && mode <= 21; }
bool RCVR_CcCutOK() { return !g_magFiltOff && !g_ccCutBad && PartMade(PART_CCCELL) && PartMade(PART_CCGRIP); }
// ...and the bowcaster's magazine bar (filters 22, 23).
static bool g_bcCutBad = false;
static int  g_bcBuilds = 0, g_bcFound = 0;
static bool IsBcMode(int mode) { return mode == 22 || mode == 23; }
bool RCVR_BcCutOK() { return !g_magFiltOff && !g_bcCutBad && PartMade(PART_BCSHELL); }
// ...and the rocket launcher's drum (filters 24 - 27).
static bool g_rlCutBad = false;
static int  g_rlBuilds = 0, g_rlFound = 0;
static bool IsRlMode(int mode) { return mode >= 24 && mode <= 27; }
bool RCVR_RlCutOK() { return !g_magFiltOff && !g_rlCutBad && PartMade(PART_RLDRUM) && PartMade(PART_RLROCKETS) && PartMade(PART_RLROCKA); }
static MagFilt* BuildMagFiltImpl(IDirect3DDevice9* dev, IDirect3DIndexBuffer9* ib, IDirect3DVertexBuffer9* vb0, INT base, UINT minV, UINT numV, UINT si, UINT n, int mode);
static MagFilt* BuildMagFilt(IDirect3DDevice9* dev, IDirect3DIndexBuffer9* ib, IDirect3DVertexBuffer9* vb0, INT base, UINT minV, UINT numV, UINT si, UINT n, int mode)
{
    g_barrelSorted = false;
    MagFilt* f = BuildMagFiltImpl(dev, ib, vb0, base, minV, numV, si, n, mode);
    if (mode >= 5 && mode <= 7 && !g_barrelCutBad) {
        if (!g_barrelSorted) { g_barrelCutBad = true; Log("Attachments: the blaster model's pieces can't be sorted - its barrel stays part of the gun"); }
        else if (++g_barrelBuilds >= (g_art.part[PART_BARREL].boxOnly ? 16 : 4) && g_barrelFound == 0) { g_barrelCutBad = true; Log("Attachments: no blaster barrel found in the blaster's model (another model?) - the barrel stays part of the gun"); }
    }
    if (IsSmgMode(mode) && !g_smgCutBad) {
        if (!g_barrelSorted) { g_smgCutBad = true; Log("Physical reload: the SMG model's pieces can't be sorted - its clip and latch stay as the model has them"); }
        else if (++g_smgBuilds >= 2 && g_smgFound == 0) { g_smgCutBad = true; Log("Physical reload: no clip or latch found in the SMG's model (another model?) - they stay as the model has them"); }
    }
    if (IsSgMode(mode) && !g_sgCutBad) {
        if (!g_barrelSorted) { g_sgCutBad = true; Log("Physical reload: the shotgun model's pieces can't be sorted - its slide and barrel stay as the model has them"); }
        else if (++g_sgBuilds >= 2 && g_sgFound == 0) { g_sgCutBad = true; Log("Physical reload: no pump slide found in the shotgun's model (another model?) - it stays as the model has it"); }
    }
    if (IsCcMode(mode) && !g_ccCutBad) {
        if (!g_barrelSorted) { g_ccCutBad = true; Log("Physical reload: the concussion rifle model's pieces can't be sorted - it stays in one piece"); }
        else if (++g_ccBuilds >= 2 && g_ccFound == 0) { g_ccCutBad = true; Log("Physical reload: no cell found in the concussion rifle's model (another model?) - it stays in one piece"); }
    }
    if (IsBcMode(mode) && !g_bcCutBad) {
        if (!g_barrelSorted) { g_bcCutBad = true; Log("Physical reload: the bowcaster model's triangles can't be read - it reloads the game's way"); }
        else if (++g_bcBuilds >= 2 && g_bcFound == 0) { g_bcCutBad = true; Log("Physical reload: no magazine bar found in the bowcaster's model (another model?) - it reloads the game's way"); }
    }
    if (IsRlMode(mode) && !g_rlCutBad) {
        if (!g_barrelSorted) { g_rlCutBad = true; Log("Physical reload: the rocket launcher model's triangles can't be read - it reloads the game's way"); }
        else if (++g_rlBuilds >= 2 && g_rlFound == 0) { g_rlCutBad = true; Log("Physical reload: no drum found in the rocket launcher's model (another model?) - it reloads the game's way"); }
    }
    if (IsBlHandleMode(mode) && !g_blHandleCutBad) {
        if (!g_barrelSorted) { g_blHandleCutBad = true; Log("Physical reload: the DC-17m blaster model's triangles can't be sorted - charging handle stays fixed"); }
        else if (++g_blHandleBuilds >= 8 && g_blHandleFound == 0) { g_blHandleCutBad = true; Log("Physical reload: no charging handle found in the DC-17m blaster model - charging handle stays fixed"); }
    }
    return f;
}
static MagFilt* BuildMagFiltImpl(IDirect3DDevice9* dev, IDirect3DIndexBuffer9* ib, IDirect3DVertexBuffer9* vb0, INT base, UINT minV, UINT numV, UINT si, UINT n, int mode)
{
    static int logs = 0, mlogs = 0;
    {
        static DWORD win = 0; static int builds = 0;
        DWORD now = GetTickCount();
        if (now - win > 2000) { win = now; builds = 0; }
        if (++builds > 80) { g_magFiltOff = true; Log("Physical reload: the gun model's buffers change every frame - its own cell stays drawn"); }
    }
    MagFilt* f = &g_magFilt[g_numMagFilt < kMagFiltN ? g_numMagFilt++ : (g_magFiltNext++ % kMagFiltN)];
    if (f->ib) { f->ib->Release(); f->ib = nullptr; }
    f->src = ib; f->vb = vb0; f->base = base; f->minV = minV; f->numV = numV; f->si = si; f->n = n; f->mode = mode; f->keep = 0; f->whole = false;
    f->none = MagMode(mode);                     // can't sort the pieces: a cell stays drawn, but a module alone draws nothing
    // where the positions are
    UINT stream = 0, posOff = 0; bool ok = true;
    IDirect3DVertexDeclaration9* decl = nullptr;
    if (SUCCEEDED(dev->GetVertexDeclaration(&decl)) && decl) {
        D3DVERTEXELEMENT9 el[MAXD3DDECLLENGTH + 1]; UINT ne = MAXD3DDECLLENGTH + 1;
        ok = false;
        if (SUCCEEDED(decl->GetDeclaration(el, &ne)))
            for (UINT i = 0; i < ne && el[i].Stream != 0xFF; ++i)
                if (el[i].Usage == D3DDECLUSAGE_POSITION && el[i].UsageIndex == 0 && el[i].Type == D3DDECLTYPE_FLOAT3) { stream = el[i].Stream; posOff = el[i].Offset; ok = true; break; }
        decl->Release();
    }
    if (!ok) { if (logs++ < 3) Log("Physical reload: gun mesh positions not readable - its own cell stays drawn"); return f; }
    IDirect3DVertexBuffer9* vb = nullptr; UINT vbOff = 0, stride = 0;
    if (FAILED(dev->GetStreamSource(stream, &vb, &vbOff, &stride)) || !vb || stride < 12 || posOff + 12 > stride) { if (vb) vb->Release(); return f; }
    D3DINDEXBUFFER_DESC id; ib->GetDesc(&id);
    UINT isz = id.Format == D3DFMT_INDEX32 ? 4 : 2, ni = n * 3;
    static UINT* idx = nullptr; static UINT idxCap = 0;
    if (ni > idxCap) { free(idx); idx = (UINT*)malloc(ni * 2 * sizeof(UINT)); idxCap = idx ? ni * 2 : 0; }
    void* ip = nullptr; bool iLocked = false;
    if (!idx || !ReadBuffer(ib, si * isz, ni * isz, &ip, iLocked)) {
        vb->Release(); if (logs++ < 3) Log("Physical reload: gun mesh indices not readable - its own cell stays drawn"); return f;
    }
    for (UINT i = 0; i < ni; ++i) idx[i] = isz == 2 ? ((const uint16_t*)ip)[i] : ((const uint32_t*)ip)[i];
    if (iLocked) ib->Unlock();
    UINT lo = 0xFFFFFFFFu, hi = 0;
    for (UINT i = 0; i < ni; ++i) { if (idx[i] < lo) lo = idx[i]; if (idx[i] > hi) hi = idx[i]; }
    UINT nv = hi - lo + 1;
    if (ni == 0 || nv > 65536) { vb->Release(); return f; }
    void* vp = nullptr; bool vLocked = false;
    if (!ReadBuffer(vb, vbOff + (UINT)((INT)lo + base) * stride, nv * stride, &vp, vLocked)) {
        vb->Release(); if (logs++ < 3) Log("Physical reload: gun mesh vertices not readable - its own cell stays drawn"); return f;
    }
    static float* pos = nullptr; static int* par = nullptr; static UINT cap = 0;
    if (nv > cap) {
        free(pos); free(par); pos = (float*)malloc(nv * 2 * 12); par = (int*)malloc(nv * 2 * sizeof(int));
        cap = (pos && par) ? nv * 2 : 0;
    }
    if (!cap) { if (vLocked) vb->Unlock(); vb->Release(); return f; }
    for (UINT i = 0; i < nv; ++i) memcpy(pos + i * 3, (const uint8_t*)vp + i * stride + posOff, 12);
    if (vLocked) vb->Unlock();
    vb->Release();
    // connected pieces (union-find over the triangles)
    for (UINT i = 0; i < nv; ++i) par[i] = (int)i;
    auto find = [&](int a) { while (par[a] != a) { par[a] = par[par[a]]; a = par[a]; } return a; };
    for (UINT t = 0; t < n; ++t) {
        int a = find((int)(idx[t * 3] - lo)), b = find((int)(idx[t * 3 + 1] - lo)), c = find((int)(idx[t * 3 + 2] - lo));
        par[b] = a; par[find(c)] = find(a);
    }
    // bounding box per piece (indexed by root)
    static float* bb = nullptr; static UINT bbCap = 0;
    if (nv > bbCap) { free(bb); bb = (float*)malloc(nv * 2 * 6 * sizeof(float)); bbCap = bb ? nv * 2 : 0; }
    if (!bbCap) return f;
    for (UINT i = 0; i < nv; ++i) { float* b = bb + i * 6; b[0] = b[1] = b[2] = 1e30f; b[3] = b[4] = b[5] = -1e30f; }
    for (UINT i = 0; i < nv; ++i) {
        float* b = bb + find((int)i) * 6; const float* p = pos + i * 3;
        for (int k = 0; k < 3; ++k) { if (p[k] < b[k]) b[k] = p[k]; if (p[k] > b[3 + k]) b[3 + k] = p[k]; }
    }
    static UINT* keep = nullptr; static UINT keepCap = 0;
    if (ni > keepCap) { free(keep); keep = (UINT*)malloc(ni * 2 * sizeof(UINT)); keepCap = keep ? ni * 2 : 0; }
    if (!keepCap) return f;
    UINT nk = 0, dropped = 0; int side = 0;
    if (IsBlHandleMode(mode)) {
        // DC-17m blaster left-side charging handle (RCR): 36 disjoint triangles inside PART_BLHANDLE.box.
        // Mode 28: without handle; mode 29: without handle AND without cell (matching mode 1); mode 30: handle only.
        g_barrelSorted = true;
        if (mode == 29 && g_cfg.moddedAssetCompat && nv > 0) {
            float dlo[3] = { 1e30f, 1e30f, 1e30f }, dhi[3] = { -1e30f, -1e30f, -1e30f };
            for (UINT i = 0; i < nv; ++i)
                for (int k = 0; k < 3; ++k) {
                    float v = pos[i * 3 + k];
                    if (v < dlo[k]) dlo[k] = v;
                    if (v > dhi[k]) dhi[k] = v;
                }
            if (MagPiece(1, dlo, dhi)) {
                f->none = false; f->whole = false; f->keep = 0;
                return f;
            }
        }
        const float* hb = g_art.part[PART_BLHANDLE].box;
        const float pad = 0.06f;
        auto inH = [&](const float* p) {
            return p[0] >= hb[0] - pad && p[0] <= hb[3] + pad &&
                   p[1] >= hb[1] - pad && p[1] <= hb[4] + pad &&
                   p[2] >= hb[2] - pad && p[2] <= hb[5] + pad;
        };
        UINT nHandle = 0, nCell = 0;
        for (UINT t = 0; t < n; ++t) {
            const float* v0 = pos + (idx[t * 3] - lo) * 3;
            const float* v1 = pos + (idx[t * 3 + 1] - lo) * 3;
            const float* v2 = pos + (idx[t * 3 + 2] - lo) * 3;
            bool hTri = inH(v0) && inH(v1) && inH(v2);
            bool cTri = false;
            if (mode == 29) {
                const float* rb = bb + find((int)(idx[t * 3] - lo)) * 6;
                cTri = MagPiece(1, rb, rb + 3);
            }
            nHandle += hTri; nCell += cTri;
            bool k = (mode == 30) ? hTri : (mode == 28) ? !hTri : (!hTri && !cTri);
            if (!k) { ++dropped; continue; }
            keep[nk++] = idx[t * 3]; keep[nk++] = idx[t * 3 + 1]; keep[nk++] = idx[t * 3 + 2];
        }
        if (nHandle) ++g_blHandleFound;
        f->none = false;
        f->whole = dropped == 0;
        if (dropped && nk) {
            IDirect3DIndexBuffer9* nib = nullptr;
            if (FAILED(dev->CreateIndexBuffer(nk * isz, D3DUSAGE_WRITEONLY, id.Format, g_devEx ? D3DPOOL_DEFAULT : D3DPOOL_MANAGED, &nib, nullptr))) { f->none = MagMode(mode); return f; }
            void* dst = nullptr;
            if (FAILED(nib->Lock(0, nk * isz, &dst, 0)) || !dst) { nib->Release(); f->none = MagMode(mode); return f; }
            for (UINT i = 0; i < nk; ++i) { if (isz == 2) ((uint16_t*)dst)[i] = (uint16_t)keep[i]; else ((uint32_t*)dst)[i] = keep[i]; }
            nib->Unlock();
            f->ib = nib; f->keep = nk / 3;
        } else if (!nk) f->keep = 0;
        static int bhl = 0;
        if ((nHandle || nCell) && bhl++ < 10)
            Log("Physical reload: DC-17m blaster charging handle, %s - %u of %u tris (handle %u, cell %u)",
                mode == 28 ? "without handle" : mode == 29 ? "without handle & cell" : "handle only",
                nk / 3, n, nHandle, nCell);
        return f;
    }
    if (IsSgMode(mode)) {
        // The shotgun: its slide is every piece most of whose points are the slide's; the shells painted in its window
        // are the long pieces all of whose points are theirs; its barrel assembly is the rest from the receiver's front
        // face (x 7.5) on; the receiver is what's left.
        static int* sc = nullptr; static UINT scCap = 0;
        if (nv > scCap) { free(sc); sc = (int*)malloc(nv * 2 * 3 * sizeof(int)); scCap = sc ? nv * 2 : 0; }
        if (!scCap) return f;
        for (UINT i = 0; i < nv * 3; ++i) sc[i] = 0;
        for (UINT i = 0; i < nv; ++i) {
            int r = find((int)i); sc[r * 3] += 1;
            if (ModulePoint(PL_SGSLIDE, pos + i * 3)) sc[r * 3 + 1] += 1;
            if (ModulePoint(PL_SGSHELLS, pos + i * 3)) sc[r * 3 + 2] += 1;
        }
        auto slide  = [&](int r) { return sc[r * 3 + 1] * 2 >= sc[r * 3]; };
        auto shells = [&](int r) { const float* b = bb + r * 6; return sc[r * 3 + 2] == sc[r * 3] && b[3] - b[0] >= 8.0f; };
        auto barrelP = [&](int r) { return !slide(r) && !shells(r) && bb[r * 6] >= 7.5f; };
        g_barrelSorted = true;                   // (read by BuildMagFilt)
        UINT nSlide = 0, nShells = 0, nBarrel = 0;
        for (UINT t = 0; t < n; ++t) {
            int r = find((int)(idx[t * 3] - lo));
            bool sl = slide(r), sh = !sl && shells(r), ba = !sl && !sh && barrelP(r);
            nSlide += sl; nShells += sh; nBarrel += ba;
            bool k = mode == 14 ? !sl && !sh : mode == 15 ? sl : mode == 16 ? !sl && !sh && !ba : ba;
            if (!k) { ++dropped; continue; }
            keep[nk++] = idx[t * 3]; keep[nk++] = idx[t * 3 + 1]; keep[nk++] = idx[t * 3 + 2];
        }
        if (nSlide) ++g_sgFound;
        f->none = false;
        f->whole = dropped == 0;
        if (dropped && nk) {
            IDirect3DIndexBuffer9* nib = nullptr;
            if (FAILED(dev->CreateIndexBuffer(nk * isz, D3DUSAGE_WRITEONLY, id.Format, g_devEx ? D3DPOOL_DEFAULT : D3DPOOL_MANAGED, &nib, nullptr))) { f->none = MagMode(mode); return f; }
            void* dst = nullptr;
            if (FAILED(nib->Lock(0, nk * isz, &dst, 0)) || !dst) { nib->Release(); f->none = MagMode(mode); return f; }
            for (UINT i = 0; i < nk; ++i) { if (isz == 2) ((uint16_t*)dst)[i] = (uint16_t)keep[i]; else ((uint32_t*)dst)[i] = keep[i]; }
            nib->Unlock();
            f->ib = nib; f->keep = nk / 3;
        } else if (!nk) f->keep = 0;             // (nothing of it in this part of the model: nothing drawn)
        static int sgl = 0;
        if (sgl++ < 12) Log("Physical reload: shotgun model, %s - %u of %u triangles (slide %u, painted shells %u, barrel assembly %u)",
                            mode == 14 ? "without its slide" : mode == 15 ? "its slide" : mode == 16 ? "its receiver" : "its barrel assembly",
                            nk / 3, n, nSlide, nShells, nBarrel);
        return f;
    }
    if (IsBcMode(mode)) {
        // The bowcaster: its magazine bar and the rail in front of it are one piece in its model, so the bar is every
        // triangle all three of whose corners are the bar's.
        g_barrelSorted = true;                   // (read by BuildMagFilt)
        UINT nBar = 0;
        for (UINT t = 0; t < n; ++t) {
            bool bar = true;
            for (int v = 0; v < 3 && bar; ++v) bar = ModulePoint(PL_BCSHELL, pos + (idx[t * 3 + v] - lo) * 3);
            nBar += bar;
            bool k = mode == 22 ? !bar : bar;
            if (!k) { ++dropped; continue; }
            keep[nk++] = idx[t * 3]; keep[nk++] = idx[t * 3 + 1]; keep[nk++] = idx[t * 3 + 2];
        }
        if (nBar) ++g_bcFound;
        f->none = false;
        f->whole = dropped == 0;
        if (dropped && nk) {
            IDirect3DIndexBuffer9* nib = nullptr;
            if (FAILED(dev->CreateIndexBuffer(nk * isz, D3DUSAGE_WRITEONLY, id.Format, g_devEx ? D3DPOOL_DEFAULT : D3DPOOL_MANAGED, &nib, nullptr))) { f->none = MagMode(mode); return f; }
            void* dst = nullptr;
            if (FAILED(nib->Lock(0, nk * isz, &dst, 0)) || !dst) { nib->Release(); f->none = MagMode(mode); return f; }
            for (UINT i = 0; i < nk; ++i) { if (isz == 2) ((uint16_t*)dst)[i] = (uint16_t)keep[i]; else ((uint32_t*)dst)[i] = keep[i]; }
            nib->Unlock();
            f->ib = nib; f->keep = nk / 3;
        } else if (!nk) f->keep = 0;             // (nothing of it in this part of the model: nothing drawn)
        static int bcl = 0;
        if (bcl++ < 8) Log("Physical reload: bowcaster model, %s - %u of %u triangles (magazine bar %u)",
                           mode == 22 ? "without its magazine bar" : "its magazine bar", nk / 3, n, nBar);
        return f;
    }
    if (IsRlMode(mode)) {
        // The rocket launcher: its drum is every triangle all three of whose corners are the drum's (its frame, rockets
        // and axle share no corner with the rest of the gun); a rocket the same within the rockets' list, and the one
        // in the bottom tube within its own.
        g_barrelSorted = true;                   // (read by BuildMagFilt)
        UINT nDrum = 0, nRockets = 0, nA = 0;
        for (UINT t = 0; t < n; ++t) {
            bool drum = true, rock = true, ra = true;     // (the rockets' points are all the drum's: rock and ra need drum)
            for (int v = 0; v < 3 && drum; ++v) {
                const float* p = pos + (idx[t * 3 + v] - lo) * 3;
                drum = ModulePoint(PL_RLDRUM, p);
                rock = rock && drum && ModulePoint(PL_RLROCKETS, p);
                ra = ra && rock && ModulePoint(PL_RLROCKA, p);
            }
            rock = rock && drum; ra = ra && rock;
            nDrum += drum; nRockets += rock; nA += ra;
            bool k = mode == 24 ? !drum : mode == 25 ? drum && !rock : mode == 26 ? ra : drum;
            if (!k) { ++dropped; continue; }
            keep[nk++] = idx[t * 3]; keep[nk++] = idx[t * 3 + 1]; keep[nk++] = idx[t * 3 + 2];
        }
        if (nDrum && nA) ++g_rlFound;
        f->none = false;
        f->whole = dropped == 0;
        if (dropped && nk) {                     // (no index buffer for a part: the drum can't be drawn apart - the game's own
            IDirect3DIndexBuffer9* nib = nullptr;  //  reload from now on, rather than a drum drawn twice or not at all)
            auto fail = [&]() { f->none = MagMode(mode); if (!g_rlCutBad) { g_rlCutBad = true; Log("Physical reload: no index buffer for a part of the rocket launcher - it reloads the game's way"); } };
            if (FAILED(dev->CreateIndexBuffer(nk * isz, D3DUSAGE_WRITEONLY, id.Format, g_devEx ? D3DPOOL_DEFAULT : D3DPOOL_MANAGED, &nib, nullptr))) { fail(); return f; }
            void* dst = nullptr;
            if (FAILED(nib->Lock(0, nk * isz, &dst, 0)) || !dst) { nib->Release(); fail(); return f; }
            for (UINT i = 0; i < nk; ++i) { if (isz == 2) ((uint16_t*)dst)[i] = (uint16_t)keep[i]; else ((uint32_t*)dst)[i] = keep[i]; }
            nib->Unlock();
            f->ib = nib; f->keep = nk / 3;
        } else if (!nk) f->keep = 0;             // (nothing of it in this part of the model: nothing drawn)
        static int rll = 0;
        if (rll++ < 10) Log("Physical reload: rocket launcher model, %s - %u of %u triangles (drum %u, its rockets %u, the bottom one %u)",
                            mode == 24 ? "without its drum" : mode == 25 ? "its drum's frame" : mode == 26 ? "one rocket" : "its whole drum",
                            nk / 3, n, nDrum, nRockets, nA);
        return f;
    }
    if (IsCcMode(mode)) {
        // The concussion rifle: its cell is every piece most of whose points are the cell's, its grip every piece most of
        // whose points are the grip's; its body is the rest.
        static int* cc = nullptr; static UINT ccCap = 0;
        if (nv > ccCap) { free(cc); cc = (int*)malloc(nv * 2 * 3 * sizeof(int)); ccCap = cc ? nv * 2 : 0; }
        if (!ccCap) return f;
        for (UINT i = 0; i < nv * 3; ++i) cc[i] = 0;
        for (UINT i = 0; i < nv; ++i) {
            int r = find((int)i); cc[r * 3] += 1;
            if (ModulePoint(PL_CCCELL, pos + i * 3)) cc[r * 3 + 1] += 1;
            if (ModulePoint(PL_CCGRIP, pos + i * 3)) cc[r * 3 + 2] += 1;
        }
        auto cell = [&](int r) { return cc[r * 3 + 1] * 2 >= cc[r * 3]; };
        auto grip = [&](int r) { return !cell(r) && cc[r * 3 + 2] * 2 >= cc[r * 3]; };
        g_barrelSorted = true;                   // (read by BuildMagFilt)
        UINT nCell = 0, nGrip = 0, nBody = 0;
        for (UINT t = 0; t < n; ++t) {
            int r = find((int)(idx[t * 3] - lo));
            bool ce = cell(r), gr = grip(r), bo = !ce && !gr;
            nCell += ce; nGrip += gr; nBody += bo;
            bool k = mode == 18 ? !ce : mode == 19 ? gr : mode == 20 ? bo : ce;
            if (!k) { ++dropped; continue; }
            keep[nk++] = idx[t * 3]; keep[nk++] = idx[t * 3 + 1]; keep[nk++] = idx[t * 3 + 2];
        }
        if (nCell) ++g_ccFound;
        f->none = false;
        f->whole = dropped == 0;
        if (dropped && nk) {
            IDirect3DIndexBuffer9* nib = nullptr;
            if (FAILED(dev->CreateIndexBuffer(nk * isz, D3DUSAGE_WRITEONLY, id.Format, g_devEx ? D3DPOOL_DEFAULT : D3DPOOL_MANAGED, &nib, nullptr))) { f->none = MagMode(mode); return f; }
            void* dst = nullptr;
            if (FAILED(nib->Lock(0, nk * isz, &dst, 0)) || !dst) { nib->Release(); f->none = MagMode(mode); return f; }
            for (UINT i = 0; i < nk; ++i) { if (isz == 2) ((uint16_t*)dst)[i] = (uint16_t)keep[i]; else ((uint32_t*)dst)[i] = keep[i]; }
            nib->Unlock();
            f->ib = nib; f->keep = nk / 3;
        } else if (!nk) f->keep = 0;             // (nothing of it in this part of the model: nothing drawn)
        static int ccl = 0;
        if (ccl++ < 12) Log("Physical reload: concussion rifle model, %s - %u of %u triangles (cell %u, grip %u, body %u)",
                            mode == 18 ? "without its cell" : mode == 19 ? "its grip" : mode == 20 ? "its body" : "its cell",
                            nk / 3, n, nCell, nGrip, nBody);
        return f;
    }
    // RCR / modded DC-17m fallback: when a module/barrel part was matched by its forward-most section box
    // (boxOnly=true in art.cpp), classify the entire draw call directly against that section's non-cell bbox.
    // This avoids rebuilding huge 10k-20k triangle buffers while keeping cells stripped where needed.
    {
        bool barrel = mode >= 5 && mode <= 7;
        int  boxPart = barrel ? PART_BARREL : mode == 2 ? PART_SNIPER : mode == 3 ? PART_AA : -1;
        if (boxPart >= 0 && PartsReady() && g_art.part[boxPart].boxOnly) {
            const float* pb = g_art.part[boxPart].box;
            float ncLo[3] = { 1e30f, 1e30f, 1e30f }, ncHi[3] = { -1e30f, -1e30f, -1e30f };
            bool anyNC = false;
            for (UINT i = 0; i < nv; ++i) {
                int r = find((int)i);
                const float* rb = bb + r * 6;
                if (MagPiece(1, rb, rb + 3)) continue;
                const float* p = pos + i * 3;
                anyNC = true;
                for (int k = 0; k < 3; ++k) { if (p[k] < ncLo[k]) ncLo[k] = p[k]; if (p[k] > ncHi[k]) ncHi[k] = p[k]; }
            }
            const float tol = 0.75f;
            bool isPartSec = anyNC;
            for (int k = 0; k < 3 && isPartSec; ++k) {
                if (fabsf(ncLo[k] - pb[k]) > tol || fabsf(ncHi[k] - pb[3 + k]) > tol) isPartSec = false;
            }
            if (barrel) {
                g_barrelSorted = true;
                if (isPartSec) ++g_barrelFound;
                if (mode == 5) {                         // blaster barrel alone
                    f->none = false;
                    f->whole = isPartSec;
                    f->keep = isPartSec ? n : 0;
                    if (isPartSec && mlogs++ < 14) Log("Attachments: blaster barrel (section box) - %u of %u triangles", n, n);
                    return f;
                }
                if (isPartSec) {                         // bare core (mode 6 or 7): drop the entire barrel section
                    f->none = false; f->whole = false; f->keep = 0;
                    static int bl = 0;
                    if (bl++ < 8) Log("Attachments: the bare DC-17 core - blaster barrel section dropped (%u triangles)", n);
                    return f;
                }
                if (mode == 6) {                         // bare core keeping cells: draw non-barrel section whole
                    f->none = false; f->whole = true; f->keep = n;
                    return f;
                }
                // mode == 7 (no barrel AND no cell): fall through to normal MagPiece(1) / wholeCell check below
            } else {                                     // mode 2 (sniper) or mode 3 (anti-armour) alone
                if (!isPartSec) {
                    f->none = false; f->whole = false; f->keep = 0;
                    return f;
                }
                for (UINT t = 0; t < n; ++t) {
                    int r = find((int)(idx[t * 3] - lo));
                    const float* b = bb + r * 6;
                    if (MagPiece(1, b, b + 3)) { ++dropped; continue; }
                    keep[nk++] = idx[t * 3]; keep[nk++] = idx[t * 3 + 1]; keep[nk++] = idx[t * 3 + 2];
                }
                f->none = false;
                f->whole = dropped == 0;
                if (dropped && nk) {
                    IDirect3DIndexBuffer9* nib = nullptr;
                    if (SUCCEEDED(dev->CreateIndexBuffer(nk * isz, D3DUSAGE_WRITEONLY, id.Format, g_devEx ? D3DPOOL_DEFAULT : D3DPOOL_MANAGED, &nib, nullptr))) {
                        void* dst = nullptr;
                        if (SUCCEEDED(nib->Lock(0, nk * isz, &dst, 0)) && dst) {
                            for (UINT i = 0; i < nk; ++i) { if (isz == 2) ((uint16_t*)dst)[i] = (uint16_t)keep[i]; else ((uint32_t*)dst)[i] = keep[i]; }
                            nib->Unlock();
                            f->ib = nib; f->keep = nk / 3;
                        } else nib->Release();
                    }
                } else if (!dropped) f->keep = n;
                if (mlogs++ < 14) Log("Attachments: %s module (section box) - %u of %u triangles", mode == 2 ? "sniper" : "anti-armour", nk / 3, n);
                return f;
            }
        }
    }
    // part vertices per piece: list A (the module / barrel / SMG clip or latch) and, for the SMG without both, list B
    bool barrel = mode >= 5 && mode <= 7;        // the blaster barrel: a piece is barrel if it has any of its own points
    bool smg = IsSmgMode(mode);                  // the SMG's clip / latch: a piece is theirs when most of its points are
    int  listA = barrel ? PL_BARREL : mode == 2 ? PL_SNIPER : mode == 3 ? PL_AA : mode == 10 ? PL_SMGLATCH : smg ? PL_SMGCLIP : 0;
    int  listB = mode == 8 ? PL_SMGLATCH : 0;
    static int* cnt = nullptr; static UINT cntCap = 0;
    if (listA && !(barrel && mode == 7 && g_art.part[PART_BARREL].boxOnly)) {
        if (nv > cntCap) { free(cnt); cnt = (int*)malloc(nv * 2 * 3 * sizeof(int)); cntCap = cnt ? nv * 2 : 0; }
        if (!cntCap) return f;
        for (UINT i = 0; i < nv * 3; ++i) cnt[i] = 0;
        for (UINT i = 0; i < nv; ++i) {
            int r = find((int)i); cnt[r * 3] += 1;
            if (ModulePoint(listA, pos + i * 3)) cnt[r * 3 + 1] += 1;
            if (listB && ModulePoint(listB, pos + i * 3)) cnt[r * 3 + 2] += 1;
        }
    }
    const bool skipBoxBarrel = barrel && mode == 7 && g_art.part[PART_BARREL].boxOnly;
    auto isA = [&](int r) { return skipBoxBarrel ? false : barrel ? cnt[r * 3 + 1] > 0 : cnt[r * 3 + 1] * 2 >= cnt[r * 3]; };
    auto isB = [&](int r) { return listB && cnt[r * 3 + 2] * 2 >= cnt[r * 3]; };
    if (barrel || smg) {
        g_barrelSorted = true;                   // (read by BuildMagFilt for both)
        for (UINT i = 0; i < nv; ++i)
            if ((UINT)find((int)i) == i && (barrel ? cnt[i * 3 + 1] > 0 : (isA((int)i) || isB((int)i)))) { if (barrel) ++g_barrelFound; else ++g_smgFound; break; }
    }
    if (!MagMode(mode)) {
        // the part alone: pieces most of whose vertices are its own (and, for the DC-17m's, never a power cell)
        bool cellCheck = mode == 2 || mode == 3 || mode == 5;
        for (UINT t = 0; t < n; ++t) {
            int r = find((int)(idx[t * 3] - lo));
            const float* b = bb + r * 6;
            if (!isA(r) || (cellCheck && MagPiece(1, b, b + 3))) { ++dropped; continue; }
            keep[nk++] = idx[t * 3]; keep[nk++] = idx[t * 3 + 1]; keep[nk++] = idx[t * 3 + 2];
        }
        f->none = false;
        f->whole = dropped == 0;                 // all of this part is module: draw it as it is
        if (dropped && nk) {
            IDirect3DIndexBuffer9* nib = nullptr;
            if (FAILED(dev->CreateIndexBuffer(nk * isz, D3DUSAGE_WRITEONLY, id.Format, g_devEx ? D3DPOOL_DEFAULT : D3DPOOL_MANAGED, &nib, nullptr))) { f->none = false; return f; }
            void* dst = nullptr;
            if (FAILED(nib->Lock(0, nk * isz, &dst, 0)) || !dst) { nib->Release(); return f; }
            for (UINT i = 0; i < nk; ++i) { if (isz == 2) ((uint16_t*)dst)[i] = (uint16_t)keep[i]; else ((uint32_t*)dst)[i] = keep[i]; }
            nib->Unlock();
            f->ib = nib; f->keep = nk / 3;
        }
        if (mlogs++ < 14) Log("%s: %s - %u of %u triangles in this part of the model", smg ? "Physical reload" : "Attachments",
                              mode == 2 ? "sniper module" : mode == 3 ? "anti-armour module" : smg ? "SMG latch" : "blaster barrel", nk / 3, n);
        return f;
    }
    int noBarrel = 0;
    bool wholeCell = false;
    if (g_cfg.moddedAssetCompat && (mode == 1 || mode == 7) && nv > 0) {
        float dlo[3] = { 1e30f, 1e30f, 1e30f }, dhi[3] = { -1e30f, -1e30f, -1e30f };
        for (UINT i = 0; i < nv; ++i)
            for (int k = 0; k < 3; ++k) {
                float v = pos[i * 3 + k];
                if (v < dlo[k]) dlo[k] = v;
                if (v > dhi[k]) dhi[k] = v;
            }
        if (MagPiece(1, dlo, dhi)) {
            wholeCell = true;
            dropped = n;
            nk = 0;
            side = dlo[1] < 0 ? -1 : 1;
        }
    }
    if (!wholeCell) {
        for (UINT t = 0; t < n; ++t) {
            int r = find((int)(idx[t * 3] - lo));
            const float* b = bb + r * 6;
            if (barrel && isA(r)) { ++dropped; ++noBarrel; continue; }               // the bare core: no barrel
            if (smg && (isA(r) || isB(r))) { ++dropped; continue; }                  // the SMG: no clip (nor latch)
            if (MagPiece(mode == 7 ? 1 : mode, b, b + 3)) { ++dropped; side = b[1] < 0 ? -1 : 1; continue; }
            keep[nk++] = idx[t * 3]; keep[nk++] = idx[t * 3 + 1]; keep[nk++] = idx[t * 3 + 2];
        }
    }
    if (!dropped) {                              // no cell (or barrel, clip, latch) in this part of the gun
        static int nl = 0;
        if (nl++ < 4) {
            float a[3] = { 1e30f, 1e30f, 1e30f }, z[3] = { -1e30f, -1e30f, -1e30f };
            for (UINT i = 0; i < nv; ++i) for (int k = 0; k < 3; ++k) { float v = pos[i * 3 + k]; if (v < a[k]) a[k] = v; if (v > z[k]) z[k] = v; }
            Log("%s: gun mesh part (%u triangles, %.1f..%.1f / %.1f..%.1f / %.1f..%.1f) has no %s in it", barrel ? "Attachments" : "Physical reload",
                n, a[0], z[0], a[1], z[1], a[2], z[2], barrel ? (mode == 7 ? "barrel or cell" : "barrel") : smg ? "clip or latch" : mode == 1 ? "cell" : "magazine");
        }
        return f;
    }
    IDirect3DIndexBuffer9* nib = nullptr;
    if (nk && FAILED(dev->CreateIndexBuffer(nk * isz, D3DUSAGE_WRITEONLY, id.Format, g_devEx ? D3DPOOL_DEFAULT : D3DPOOL_MANAGED, &nib, nullptr))) return f;
    if (nib) {
        void* dst = nullptr;
        if (FAILED(nib->Lock(0, nk * isz, &dst, 0)) || !dst) { nib->Release(); return f; }
        for (UINT i = 0; i < nk; ++i) { if (isz == 2) ((uint16_t*)dst)[i] = (uint16_t)keep[i]; else ((uint32_t*)dst)[i] = keep[i]; }
        nib->Unlock();
    }
    f->ib = nib; f->keep = nk / 3; f->none = false;
    if (barrel) {
        static int bl = 0;
        if (bl++ < 8) Log("Attachments: the bare DC-17 core - %u of %u triangles of this part of the model left out (barrel %u%s)", dropped, n, noBarrel, mode == 7 ? ", the rest its cell" : "");
    } else if (smg) {
        static int sl = 0;
        if (sl++ < 8) Log("Physical reload: the SMG drawn without its own %s - %u of %u triangles of this part of the model left out", mode == 8 ? "clip and latch" : "clip", dropped, n);
    } else if (logs++ < 6) {
        if (mode == 1) Log("Physical reload: the gun model's own power cell left out while yours is out (%u of %u triangles, mesh %s side)", dropped, n, side < 0 ? "-Y" : "+Y");
        else Log("Physical reload: the gun model's own magazine left out while yours is out (%u of %u triangles, filter %d)", dropped, n, mode);
    }
    return f;
}
static bool DrawWithoutMag(IDirect3DDevice9* dev, D3DPRIMITIVETYPE t, INT base, UINT minV, UINT numV, UINT si, UINT n, HRESULT& hr);
static HRESULT STDMETHODCALLTYPE DrawIP_Body(IDirect3DDevice9* dev, D3DPRIMITIVETYPE t, INT base, UINT minV, UINT numV, UINT si, UINT n)
{
    if (g_hideMag && t == D3DPT_TRIANGLELIST && !g_magFiltOff) { ++g_hideMagDraws; HRESULT hr; if (DrawWithoutMag(dev, t, base, minV, numV, si, n, hr)) return hr; }
    if (ModuleOnlyDraw()) return D3D_OK;        // a module alone, and this draw can't be sorted: nothing rather than the whole gun
    float c[4], vx, vy, vw, vh;
    int mode = RhwMode(dev, c, vx, vy, vw, vh);
    if (mode == 2) return D3D_OK;
    if (mode == 1) {
        bool done; HRESULT hr = DrawRHWFromBuffers(dev, t, base, minV, numV, true, si, n, c, vx, vy, vw, vh, done);
        if (done) { ++g_rhwUP; return hr; }
        ++g_rhwVB;
    }
    return oDrawIP(dev, t, base, minV, numV, si, n);
}
// The game's 3D visor is one mesh in two parts: its glass with the HUD's readouts on it (24 triangles) and the helmet's
// frame (1008). "3D HUD" draws each on its own, so the readouts can show further off than the frame round your face.
static int g_visorPart = 0;                              // 0 all, 1 its glass only, 2 its frame only
void RCVR_SetVisorPart(int part) { g_visorPart = part; }
static HRESULT STDMETHODCALLTYPE hkDrawIP(IDirect3DDevice9* dev, D3DPRIMITIVETYPE t, INT base, UINT minV, UINT numV, UINT si, UINT n)
{
    if (g_visorPart && (n <= 64) != (g_visorPart == 1)) return D3D_OK;
    if (!g_watch) return DrawIP_Body(dev, t, base, minV, numV, si, n);
    if (SkipThisDraw(dev, n, numV)) return D3D_OK;
    LightSet saved; bool sw = LightsIn(dev, saved);
    HRESULT hr = DrawIP_Body(dev, t, base, minV, numV, si, n);
    if (sw) WriteLights(dev, saved);
    return hr;
}
static bool DrawWithoutMag(IDirect3DDevice9* dev, D3DPRIMITIVETYPE t, INT base, UINT minV, UINT numV, UINT si, UINT n, HRESULT& hr)
{
    if (g_hideMag != 1 && g_hideMag != 4 && !PartsReady()) return false;   // (the parts' places not read yet: a part alone
                                                                            //  is drawn as nothing, the rest whole - and nothing kept)
    if (dev != g_magFiltDev) { RCVR_ClearMagFilter(); g_magFiltDev = dev; }
    IDirect3DIndexBuffer9* ib = nullptr;
    if (FAILED(dev->GetIndices(&ib)) || !ib) return false;
    IDirect3DVertexBuffer9* vb = nullptr; UINT off = 0, stride = 0;
    dev->GetStreamSource(0, &vb, &off, &stride);
    MagFilt* f = nullptr;
    for (int i = 0; i < g_numMagFilt; ++i) {
        MagFilt& e = g_magFilt[i];
        if (e.src == ib && e.vb == vb && e.base == base && e.minV == minV && e.numV == numV && e.si == si && e.n == n && e.mode == g_hideMag) { f = &e; break; }
    }
    if (!f) f = BuildMagFilt(dev, ib, vb, base, minV, numV, si, n, g_hideMag);
    bool done = false;
    if (f && f->whole) {
        hr = oDrawIP(dev, t, base, minV, numV, si, n);
        done = true;
    } else if (f && !f->none) {
        if (f->keep && f->ib) {
            dev->SetIndices(f->ib);
            hr = oDrawIP(dev, t, base, minV, numV, 0, f->keep);
            dev->SetIndices(ib);
        } else hr = D3D_OK;
        done = true;
    }
    if (vb) vb->Release();
    ib->Release();
    return done;
}

void RCVR_RHWStats(int& up, int& vb) { up = g_rhwUP; vb = g_rhwVB; g_rhwUP = g_rhwVB = 0; }

typedef HRESULT (STDMETHODCALLTYPE* SetVS_t)(IDirect3DDevice9*, IDirect3DVertexShader9*);
static SetVS_t oSetVS = nullptr;

// ---- c95: per-eye remap for patched vertex shaders (see vspatch.cpp)
typedef HRESULT (STDMETHODCALLTYPE* SetVSConstF_t)(IDirect3DDevice9*, UINT, const float*, UINT);
static SetVSConstF_t oSetVSConstF = nullptr;
static IDirect3DDevice9* g_c95dev = nullptr;
static float g_c95[4] = { 1, 1, 0, 0 };
extern int g_vsRemapReg, g_vsMaxConst;
static bool  g_gameUsesC95 = false;
void RCVR_SetC95(const float v[4])
{
    for (int i = 0; i < 4; ++i) g_c95[i] = v[i];
    if (g_c95dev && oSetVSConstF && !g_gameUsesC95 && (!g_vsMaxConst || g_vsMaxConst > g_vsRemapReg)) oSetVSConstF(g_c95dev, g_vsRemapReg, g_c95, 1);
}
static HRESULT STDMETHODCALLTYPE hkSetVSConstF(IDirect3DDevice9* dev, UINT start, const float* data, UINT count)
{
    HRESULT hr = oSetVSConstF(dev, start, data, count);
    UINT reg = (UINT)g_vsRemapReg;
    if (data && start <= reg && start + count > reg) {
        // The game (D3D8, 96 constants per shader) can't read this register itself; it only clears
        // big blocks now and then. Put our value back every time.
        static int n = 0;
        if (n++ == 0) Log("Game wrote a block of %u shader constants over c%u - RCVR restores it after each write", count, reg);
        oSetVSConstF(dev, reg, g_c95, 1);
    }
    return hr;
}
static HRESULT STDMETHODCALLTYPE hkSetVS(IDirect3DDevice9* dev, IDirect3DVertexShader9* vs)
{
    VR_NoteVertexShader(vs != nullptr);
    return oSetVS(dev, vs);
}

static HRESULT STDMETHODCALLTYPE hkSetTransform(IDirect3DDevice9* dev, D3DTRANSFORMSTATETYPE st, const D3DMATRIX* m)
{
    if (st == D3DTS_PROJECTION && m) {
        VR_OnProjectionFull(m); VR_OnProjection(m->_11, m->_22, m->_34);
        D3DMATRIX r = *m;
        if (VR_RemapProjection(r)) return oSetTransform(dev, st, &r);
    }
    else if (st == D3DTS_VIEW && m) VR_OnViewMatrix(m);
    return oSetTransform(dev, st, m);
}

static Present_t      oPresent      = nullptr;
static Reset_t        oReset        = nullptr;
static CreateDevice_t oCreateDevice = nullptr;

// ============================================================ Headset resolution (rcvr_ex.h)
// The picture is made with the device and with each reset, at RenderScale times the back buffer's size (capped by the
// card's largest render target, and at 8192), with a depth buffer of its own. The device's own back buffer and depth
// buffer go back on before a reset. A new setting resets the device: the game is told once that it needs resetting
// (d3d8to9's TestCooperativeLevel), and goes its own way about it, as when its resolution changes.
typedef HRESULT (STDMETHODCALLTYPE* GetBackBuffer_t)(IDirect3DDevice9*, UINT, UINT, D3DBACKBUFFER_TYPE, IDirect3DSurface9**);
static GetBackBuffer_t     oGetBackBuffer = nullptr;
static IDirect3DSurface9*  g_vbbAutoDS = nullptr;       // the device's own depth buffer, while the picture's stands in
static IDirect3DSurface9*  g_vbbRead[2] = {};           // the picture at the game's size: render target, system memory
static float  g_vbbMade = 1.0f;                         // the setting the picture was made for
static float  g_vbbSeen = 1.0f;                         // the setting as last seen, and when it changed
static double g_vbbSeenMs = 0.0;
static bool   g_vbbLinear = true;                       // filtered copies (off if the card refuses them)
static bool   g_vbbAwaiting = false;                    // a reset asked for, not come yet
static float  g_vbbApplied = -1.0f;                     // the setting the game's device was last made / reset at
static bool   g_vbbMissed = false;                      // the game didn't reset for the setting asked last (next start)
template <class T> static void VbbRel(T*& p) { if (p) { p->Release(); p = nullptr; } }
static IDirect3DSurface9* RealBackBuffer(IDirect3DDevice9* dev)
{
    IDirect3DSurface9* bb = nullptr;
    HRESULT hr = oGetBackBuffer ? oGetBackBuffer(dev, 0, 0, D3DBACKBUFFER_TYPE_MONO, &bb) : dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb);
    return SUCCEEDED(hr) ? bb : nullptr;
}
static HRESULT STDMETHODCALLTYPE hkGetBackBuffer(IDirect3DDevice9* dev, UINT sc, UINT i, D3DBACKBUFFER_TYPE t, IDirect3DSurface9** out)
{
    if (out && sc == 0 && i == 0 && g_rcvrVbb.bb && dev == g_vbbDev) { g_rcvrVbb.bb->AddRef(); *out = g_rcvrVbb.bb; return D3D_OK; }
    return oGetBackBuffer(dev, sc, i, t, out);
}
// (v164) The setting goes to 500% (300% before: with a small window that was short of what a Quest 3's top presets ask
// for). What the card or the game's memory can't take is stepped down from here, for this session, until the setting is
// changed: 0.75 of the size each time - rather than no picture in the headset, or none bigger than the window's.
static float g_vbbLimit = 100.0f;
static float VbbScale() { float s = g_cfg.renderScale; return s > g_vbbLimit ? g_vbbLimit : s; }
static UINT g_vbbMax = 8192;                            // the largest picture: the card's largest render target, and 8192
static void VbbSize(float s, UINT gw, UINT gh, UINT& w, UINT& h)
{
    if (!(s >= 1.0f)) s = 1.0f;
    float fw = (float)gw * s, fh = (float)gh * s;
    const float k = fminf(1.0f, fminf((float)g_vbbMax / fw, (float)g_vbbMax / fh));
    w = (UINT)(fw * k) & ~1u; h = (UINT)(fh * k) & ~1u;     // (even sizes: video decoders want them)
    if (w < gw) w = gw;
    if (h < gh) h = gh;
}
float RCVR_RenderScaleNow() { return g_rcvrVbb.bb ? g_rcvrVbb.sx : 1.0f; }   // (the Headset resolution in use: 1 = the game's own size)
bool RCVR_RenderSize(float s, unsigned* w, unsigned* h)
{
    if (!g_rcvrVbb.gw || !g_rcvrVbb.gh || !w || !h) return false;
    UINT a, b; VbbSize(s, g_rcvrVbb.gw, g_rcvrVbb.gh, a, b);
    *w = a; *h = b;
    return true;
}
// (menu.cpp) The size each eye is drawn at now, and how the setting stands: 0 in use, 1 about to be (the game's device
// is being reset for it), 2 at the next start (the game didn't reset). False: the game hasn't made its device yet.
bool RCVR_RenderSizeNow(unsigned* w, unsigned* h, int* state)
{
    if (!g_rcvrVbb.gw || !g_rcvrVbb.gh || !w || !h || !state) return false;
    *w = g_rcvrVbb.bb ? g_rcvrVbb.w : g_rcvrVbb.gw;
    *h = g_rcvrVbb.bb ? g_rcvrVbb.h : g_rcvrVbb.gh;
    const float s = g_cfg.renderScale;
    *state = fabsf(s - g_vbbApplied) < 0.001f ? 0 : (g_vbbMissed && fabsf(s - g_vbbMade) < 0.001f) ? 2 : 1;
    return true;
}
static void VbbRelease(IDirect3DDevice9* dev)          // dev: its own back buffer and depth buffer put back on it first
{
    if (dev && dev == g_vbbDev && g_rcvrVbb.bb) {
        IDirect3DSurface9* bb = RealBackBuffer(dev);
        if (bb) { dev->SetRenderTarget(0, bb); bb->Release(); }
        dev->SetDepthStencilSurface(g_vbbAutoDS);
    }
    VbbRel(g_vbbRead[0]); VbbRel(g_vbbRead[1]);
    VbbRel(g_vbbAutoDS); VbbRel(g_rcvrVbb.ds); VbbRel(g_rcvrVbb.bb);
    g_rcvrVbb.sx = g_rcvrVbb.sy = 1.0f; g_rcvrVbb.w = g_rcvrVbb.h = 0;
}
static void VbbCreate(IDirect3DDevice9* dev, const D3DPRESENT_PARAMETERS* pp)
{
    VbbRelease(nullptr);
    g_vbbDev = dev;
    IDirect3DSurface9* real = dev ? RealBackBuffer(dev) : nullptr;
    if (!real) return;
    D3DSURFACE_DESC d = {};
    HRESULT hd = real->GetDesc(&d);
    real->Release();
    if (FAILED(hd) || !d.Width || !d.Height) return;
    g_rcvrVbb.gw = d.Width; g_rcvrVbb.gh = d.Height;
    g_vbbMade = g_vbbSeen = g_cfg.renderScale;
    g_vbbApplied = g_cfg.renderScale; g_vbbMissed = false;   // (the menu: this setting is the one in use)
    // without GPU frame sharing each eye goes through the game's own 2 GB of memory, three copies of it: 300% at most
    if (g_cfg.renderScale > 3.0f && (!g_devEx || !g_cfg.gpuShare) && g_vbbLimit > 3.0f) {
        g_vbbLimit = 3.0f;
        Log("Headset resolution %.0f%%: 300%% used - more than that needs GPU frame sharing (GpuFrameSharing=1)", g_cfg.renderScale * 100.0f);
    }
    float s = VbbScale();
    if (s < 1.01f) return;                                   // 100%: the game draws into its own back buffer, as it always has
    if (!VR_Ready()) { Log("Headset resolution %.0f%%: not used - VR isn't running", s * 100.0f); return; }
    D3DCAPS9 caps = {};
    if (SUCCEEDED(dev->GetDeviceCaps(&caps)) && caps.MaxTextureWidth && caps.MaxTextureHeight) {
        g_vbbMax = caps.MaxTextureWidth < caps.MaxTextureHeight ? caps.MaxTextureWidth : caps.MaxTextureHeight;
        if (g_vbbMax > 8192) g_vbbMax = 8192;
    }
    UINT w = 0, h = 0;
again:
    VbbSize(s, d.Width, d.Height, w, h);
    if (w <= d.Width && h <= d.Height) return;
    const bool lockable = pp && (pp->Flags & D3DPRESENTFLAG_LOCKABLE_BACKBUFFER) && d.MultiSampleType == D3DMULTISAMPLE_NONE;
    IDirect3DSurface9* bb = nullptr; IDirect3DSurface9* ds = nullptr; IDirect3DSurface9* own = nullptr;
    HRESULT hr = dev->CreateRenderTarget(w, h, d.Format, d.MultiSampleType, d.MultiSampleQuality, lockable, &bb, nullptr);
    if (SUCCEEDED(hr) && pp && pp->EnableAutoDepthStencil) {
        if (FAILED(dev->GetDepthStencilSurface(&own))) own = nullptr;
        hr = dev->CreateDepthStencilSurface(w, h, pp->AutoDepthStencilFormat, d.MultiSampleType, d.MultiSampleQuality,
                                            (pp->Flags & D3DPRESENTFLAG_DISCARD_DEPTHSTENCIL) != 0, &ds, nullptr);
    }
    if (FAILED(hr) || !bb) {
        VbbRel(bb); VbbRel(ds); VbbRel(own);
        // (from the size it came to, not the setting: that may have been cut to the largest picture already)
        const float next = 0.75f * fminf((float)w / (float)d.Width, (float)h / (float)d.Height);
        Log("Headset resolution %.0f%%: a %ux%u picture couldn't be made (0x%08lX) - %s", s * 100.0f, w, h, hr,
            next >= 1.01f ? "trying a smaller one" : "each eye stays at the game's own size");
        if (next < 1.01f) return;
        s = g_vbbLimit = next;
        goto again;
    }
    dev->SetRenderTarget(0, bb);
    if (ds) dev->SetDepthStencilSurface(ds);
    g_rcvrVbb.bb = bb; g_rcvrVbb.ds = ds; g_vbbAutoDS = own;
    g_rcvrVbb.w = w; g_rcvrVbb.h = h;
    g_rcvrVbb.sx = (float)w / (float)d.Width; g_rcvrVbb.sy = (float)h / (float)d.Height;
    memset(&g_rcvrVbb.gameVp, 0, sizeof(g_rcvrVbb.gameVp)); memset(&g_rcvrVbb.setVp, 0, sizeof(g_rcvrVbb.setVp));
    Log("Headset resolution %.0f%%: the game draws each eye at %ux%u (its own back buffer, the window's picture, is %ux%u)",
        s * 100.0f, w, h, d.Width, d.Height);
}
// (vr.cpp) The picture was made, but what's needed to get it to the headset wasn't: one step smaller (maxScale: or that
// many times the game's size at most), through a device reset as for a changed setting (VbbWatch).
void RCVR_RenderTooBig(const char* why, float maxScale = 0.0f)
{
    if (!g_rcvrVbb.bb) return;                               // (the game's own size: nothing to take off)
    const float now = fminf(g_rcvrVbb.sx, g_rcvrVbb.sy);
    float to = maxScale > 0.0f ? maxScale : now * 0.75f;
    if (to >= now - 0.01f || to >= g_vbbLimit - 0.001f) return;   // (small enough, or asked for already)
    if (to < 1.01f) to = 1.0f;
    g_vbbLimit = to;
    g_vbbMade = -1.0f;                                       // (VbbWatch: made anew)
    Log("Headset resolution: %ux%u is too big here (%s) - down to %.0f%% of the game's size", g_rcvrVbb.w, g_rcvrVbb.h, why, to * 100.0f);
}
// Before a frame goes to the window: the picture shrunk into the real back buffer.
static void VbbToWindow(IDirect3DDevice9* dev)
{
    if (!g_rcvrVbb.bb || dev != g_vbbDev) return;
    IDirect3DSurface9* bb = RealBackBuffer(dev);
    if (!bb) return;
    HRESULT hr = dev->StretchRect(g_rcvrVbb.bb, nullptr, bb, nullptr, g_vbbLinear ? D3DTEXF_LINEAR : D3DTEXF_NONE);
    if (FAILED(hr) && g_vbbLinear) {
        g_vbbLinear = false;
        Log("Headset resolution: the card can't shrink the picture filtered (0x%08lX) - a plain copy to the window", hr);
        dev->StretchRect(g_rcvrVbb.bb, nullptr, bb, nullptr, D3DTEXF_NONE);
    }
    bb->Release();
}
IDirect3DSurface9* RcvrVbbReadback(IDirect3DDevice9* dev)
{
    if (!g_rcvrVbb.bb || !dev || dev != g_vbbDev) return nullptr;
    D3DSURFACE_DESC d = {};
    if (FAILED(g_rcvrVbb.bb->GetDesc(&d))) return nullptr;
    if (!g_vbbRead[0] && FAILED(dev->CreateRenderTarget(g_rcvrVbb.gw, g_rcvrVbb.gh, d.Format, D3DMULTISAMPLE_NONE, 0, FALSE, &g_vbbRead[0], nullptr))) {
        g_vbbRead[0] = nullptr; return nullptr;
    }
    if (!g_vbbRead[1] && FAILED(dev->CreateOffscreenPlainSurface(g_rcvrVbb.gw, g_rcvrVbb.gh, d.Format, D3DPOOL_SYSTEMMEM, &g_vbbRead[1], nullptr))) {
        g_vbbRead[1] = nullptr; return nullptr;
    }
    if (FAILED(dev->StretchRect(g_rcvrVbb.bb, nullptr, g_vbbRead[0], nullptr, g_vbbLinear ? D3DTEXF_LINEAR : D3DTEXF_NONE))) return nullptr;
    if (FAILED(dev->GetRenderTargetData(g_vbbRead[0], g_vbbRead[1]))) return nullptr;
    return g_vbbRead[1];
}
// Each frame: a changed setting, once it has stayed put for 0.7 s (the slider is held through several), resets the device.
static void VbbWatch()
{
    static LONG unscaledSeen = 0;
    if (g_rcvrVbb.unscaled != unscaledSeen && unscaledSeen < 3) {
        unscaledSeen = g_rcvrVbb.unscaled;
        Log("Headset resolution: the game copied a picture from memory into its back buffer (%ld so far) - it can't be scaled, "
            "so it shows at the game's size in the top left corner", (long)unscaledSeen);
    }
    static LONG scaledSeen = 0, staleSeen = 0;            // (the game's own render targets made bigger: rcvr_ex.h)
    static int scaledLogs = 0, staleLogs = 0;
    if (g_rcvrVbb.scaledRTs != scaledSeen) {
        scaledSeen = g_rcvrVbb.scaledRTs;
        if (scaledLogs < 6) {
            ++scaledLogs;
            Log("Headset resolution: the game's own render targets made bigger with the picture too (%ld so far; the last %ux%u for "
                "the %ux%u it asked for) - with its frame effects on it draws the world into one, off the screen", (long)scaledSeen,
                g_rcvrVbb.lastW, g_rcvrVbb.lastH, g_rcvrVbb.lastGw, g_rcvrVbb.lastGh);
        }
    }
    if (g_rcvrVbb.staleRTs != staleSeen) {
        staleSeen = g_rcvrVbb.staleRTs;
        if (staleLogs < 3) {
            ++staleLogs;
            Log("Headset resolution: one of the game's own render targets is at the game's size or an earlier one (it couldn't be "
                "made bigger, or it's from before the size changed) - what the game draws into it is at that size");
        }
    }
    if (g_vbbAwaiting && !g_rcvrVbb.wantReset) {             // (d3d8to9 stopped asking after 2 s: the game didn't reset)
        g_vbbAwaiting = false;
        g_vbbMissed = true;
        Log("Headset resolution: the game didn't reset its graphics device - the new size applies when the game next starts, "
            "or when its resolution changes");
    }
    const float s = g_cfg.renderScale;
    const double now = VR_NowMs();
    if (s != g_vbbSeen) { g_vbbSeen = s; g_vbbSeenMs = now; g_vbbLimit = 100.0f; return; }   // (a new setting: tried afresh)
    if (s == g_vbbMade || now - g_vbbSeenMs < 700.0 || !g_vbbDev || !VR_Ready()) return;
    g_vbbMade = s;
    g_vbbMissed = false;
    if (g_rcvrVbb.wantReset) return;
    g_rcvrVbb.wantResetAt = 0;
    g_vbbAwaiting = true;
    InterlockedExchange(&g_rcvrVbb.wantReset, 1);
    Log("Headset resolution %.0f%%: the game's device is reset to draw at the new size", s * 100.0f);
}

// (v168) Fullscreen, a monitor slower than the headset can hold the whole game to its refresh rate even with vsync off:
// a player's 90 Hz headset ran at 89 frames a second until the device's first reset (a new Headset resolution), and at
// 60.0 from then on at any size, 100% too, with the time spent waiting for the GPU. So the monitor gets a picture at most
// every 2.5 of its refreshes: the one before is on the screen by then, and nothing waits for it. The headset gets every
// frame. In a window (the desktop takes what it wants) and with a monitor as fast as the headset, nothing changes.
static bool   g_monFull = false;                         // the game is fullscreen
static float  g_monHz = 0.0f;                            // the monitor's refresh rate (0: not known)
static double g_monLast = 0.0;                           // the last picture it got
static void MonitorNote(IDirect3DDevice9* dev, const D3DPRESENT_PARAMETERS* pp)
{
    D3DDISPLAYMODE m = {};
    g_monFull = pp && !pp->Windowed;
    g_monHz = dev && SUCCEEDED(dev->GetDisplayMode(0, &m)) && m.RefreshRate > 20 ? (float)m.RefreshRate : 0.0f;
    Log("Monitor: %.0f Hz, the game %s, vsync %s", g_monHz, g_monFull ? "fullscreen" : "in a window",
        pp && pp->PresentationInterval == D3DPRESENT_INTERVAL_IMMEDIATE ? "off" : "on");
}
static bool MonitorSkips()
{
    if (!g_cfg.monitorLimit || !g_monFull || g_monHz <= 0.0f || !VR_Ready() || g_monHz >= VR_HeadsetHz() - 2.0f) return false;
    static bool said = false;
    if (!said) { said = true; Log("Monitor: slower than the headset (%.0f Hz) - it gets fewer pictures, the headset every one (MonitorLimit=1)", VR_HeadsetHz()); }
    const double now = VR_NowMs();
    if (now - g_monLast < 2500.0 / g_monHz) return true;
    g_monLast = now;
    return false;
}

static HRESULT STDMETHODCALLTYPE hkPresent(IDirect3DDevice9* dev, const RECT* src, const RECT* dst, HWND wnd, const RGNDATA* dirty)
{
    if (!VR_OnPresent(dev)) return D3D_OK;   // dual rendering: first eye is captured, not shown
    VbbWatch();
    if (MonitorSkips()) return D3D_OK;       // (a slow monitor, fullscreen: not this one)
    VbbToWindow(dev);                        // (Headset resolution: the picture into the window's back buffer)
    double t0 = VR_NowMs();
    HRESULT hr = oPresent(dev, src, dst, wnd, dirty);
    VR_FrameTime(FT_PRESENT, VR_NowMs() - t0);                                     // (the hitch log)
    if (g_devEx && FAILED(hr)) g_rcvrEx.presentFailed = 1;                        // (d3d8to9 then asks the 9Ex device what's up)
    if (hr == S_PRESENT_OCCLUDED || hr == S_PRESENT_MODE_CHANGED) hr = D3D_OK;   // 9Ex status codes a Direct3D 8 game doesn't know
    else if (hr == D3DERR_DEVICEHUNG || hr == D3DERR_DEVICEREMOVED) {             // 9Ex: the GPU was reset - let the game try its lost-device way
        static int logs = 0;
        if (logs++ < 3) Log("Direct3D 9Ex: Present says the graphics card was reset (0x%08lX) - passed to the game as a lost device", hr);
        hr = D3DERR_DEVICELOST;
    }
    return hr;
}

// (v167) The game's vsync (it only applies fullscreen) holds every Present for the monitor: a 60 Hz one holds the
// headset at 60 frames a second. With VR running SteamVR paces the frames, so it's left out. A flat game keeps it.
static void NoMonitorVsync(D3DPRESENT_PARAMETERS* pp)
{
    if (!pp || !VR_Ready() || pp->PresentationInterval == D3DPRESENT_INTERVAL_IMMEDIATE) return;
    pp->PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;
    static bool said = false;
    if (!said) { said = true; Log("The game's vsync is on: left out in VR (it would hold the headset to the monitor's refresh rate)"); }
}

static HRESULT STDMETHODCALLTYPE hkReset(IDirect3DDevice9* dev, D3DPRESENT_PARAMETERS* pp)
{
    NoMonitorVsync(pp);
    VR_OnDeviceReset();   // our D3DPOOL_DEFAULT surfaces must be gone or Reset fails
    VbbRelease(dev);      // (and the Headset resolution picture: the device's own back buffer and depth buffer go back on)
    HRESULT hr = oReset(dev, pp);
    if (SUCCEEDED(hr)) RCVR_SetC95(g_c95);
    Log("Device Reset -> 0x%08lX (%ux%u)", hr, pp ? pp->BackBufferWidth : 0, pp ? pp->BackBufferHeight : 0);
    if (SUCCEEDED(hr)) MonitorNote(dev, pp);
    if (SUCCEEDED(hr)) { g_rcvrVbb.wantReset = 0; g_rcvrVbb.wantResetAt = 0; g_vbbAwaiting = false; VbbCreate(dev, pp); }
    return hr;
}

static HRESULT STDMETHODCALLTYPE hkCreateDevice(IDirect3D9* d3d, UINT adapter, D3DDEVTYPE type, HWND wnd, DWORD flags,
                                                D3DPRESENT_PARAMETERS* pp, IDirect3DDevice9** out)
{
    static bool inner = false;            // a plain device made from in here (below) through the same hooked vtable
    if (inner) return oCreateDevice(d3d, adapter, type, wnd, flags, pp, out);
    if (VR_Init()) NoMonitorVsync(pp);
    VbbRelease(nullptr); g_vbbDev = nullptr;   // (a Headset resolution picture of an earlier device: let go)
    static int kind = -1;                 // decided with the first device, kept for any later one: 1 9Ex, 0 plain
    HRESULT hr = E_FAIL;
    bool made = false;
    IDirect3D9Ex* d3dEx = nullptr;
    if (out && pp && kind != 0 && SUCCEEDED(d3d->QueryInterface(__uuidof(IDirect3D9Ex), (void**)&d3dEx)) && d3dEx) {
        // GPU frame sharing (the Direct3D object is a 9Ex one): a 9Ex device, whose pictures can be shared with
        // SteamVR's Direct3D 11 device - but only with SteamVR running, on the same graphics card. Otherwise a plain
        // device, exactly as without GPU frame sharing.
        const char* why = nullptr;
        LUID l9 = {}, l11 = {};
        if (kind < 0) {
            if (!VR_Init()) why = "SteamVR isn't running";
            else if (!VR_AdapterLuid(l11) || FAILED(d3dEx->GetAdapterLUID(adapter, &l9))) why = "the graphics adapters couldn't be compared";
            else if (l9.LowPart != l11.LowPart || l9.HighPart != l11.HighPart) why = "the game and SteamVR are on different graphics adapters";
        }
        if (!why) {
            D3DDISPLAYMODEEX fs = {};
            fs.Size = sizeof(fs); fs.Width = pp->BackBufferWidth; fs.Height = pp->BackBufferHeight;
            fs.RefreshRate = pp->FullScreen_RefreshRateInHz; fs.Format = pp->BackBufferFormat; fs.ScanLineOrdering = D3DSCANLINEORDERING_PROGRESSIVE;
            IDirect3DDevice9Ex* devEx = nullptr;
            hr = d3dEx->CreateDeviceEx(adapter, type, wnd, flags, pp, pp->Windowed ? nullptr : &fs, &devEx);
            if (SUCCEEDED(hr) && devEx) { *out = devEx; made = true; kind = 1; }
            else if (kind == 1) {
                // (a later device: stay with the 9Ex kind - the hooks are on its functions)
                Log("GPU frame sharing: CreateDeviceEx failed (0x%08lX) for a new device - trying CreateDevice on the 9Ex object", hr);
            } else why = "CreateDeviceEx failed";
        }
        if (!made && kind < 0) {
            Log("GPU frame sharing off: %s - a plain Direct3D 9 device (the eyes go through system memory)", why);
            auto real = RealProc<IDirect3D9* (WINAPI*)(UINT)>("Direct3DCreate9");
            IDirect3D9* plain = real ? real(D3D_SDK_VERSION) : nullptr;
            if (plain) {
                inner = true;
                hr = plain->CreateDevice(adapter, type, wnd, flags, pp, out);
                inner = false;
                plain->Release();            // (the device keeps its own reference)
                made = true; kind = 0;
                d3dEx->AddRef();             // (the game's Direct3D object stays as long as it did when the device held it)
            }
        }
        d3dEx->Release();
    } else if (out && pp && kind == 0) {
        // a later device after the first went plain: plain again
        auto real = RealProc<IDirect3D9* (WINAPI*)(UINT)>("Direct3DCreate9");
        IDirect3D9* plain = real ? real(D3D_SDK_VERSION) : nullptr;
        IDirect3D9Ex* isEx = nullptr;
        bool exObj = SUCCEEDED(d3d->QueryInterface(__uuidof(IDirect3D9Ex), (void**)&isEx)) && isEx;
        if (isEx) isEx->Release();
        if (plain && exObj) {
            inner = true;
            hr = plain->CreateDevice(adapter, type, wnd, flags, pp, out);
            inner = false;
            made = true;
            d3d->AddRef();
        }
        if (plain) plain->Release();
    }
    if (!made) hr = oCreateDevice(d3d, adapter, type, wnd, flags, pp, out);
    Log("CreateDevice -> 0x%08lX  backbuffer %ux%u fmt=%d windowed=%d vsync=%s",
        hr, pp->BackBufferWidth, pp->BackBufferHeight, pp->BackBufferFormat, pp->Windowed,
        pp->PresentationInterval == D3DPRESENT_INTERVAL_IMMEDIATE ? "off" : "on");
    if (SUCCEEDED(hr) && out && *out) {
        g_gameWnd = pp->hDeviceWindow ? pp->hDeviceWindow : wnd;
        IDirect3DDevice9Ex* isEx = nullptr;
        g_devEx = SUCCEEDED((*out)->QueryInterface(__uuidof(IDirect3DDevice9Ex), (void**)&isEx)) && isEx;
        if (isEx) isEx->Release();
        Log("Direct3D device: %s", g_devEx ? "9Ex - the game's managed textures and buffers live on the GPU with a copy in memory (GPU frame sharing)"
                                           : "plain Direct3D 9");
        if (pp->PresentationInterval != D3DPRESENT_INTERVAL_IMMEDIATE)
            Log("  NOTE: in-game vsync is on (VR isn't running).");
        MonitorNote(*out, pp);
        void* p = PatchVtable(*out, 17, (void*)hkPresent); if (p) oPresent = (Present_t)p;
        void* r = PatchVtable(*out, 16, (void*)hkReset);   if (r) oReset   = (Reset_t)r;
        void* t = PatchVtable(*out, 44, (void*)hkSetTransform); if (t) oSetTransform = (SetTransform_t)t;
        void* v = PatchVtable(*out, 92, (void*)hkSetVS); if (v) oSetVS = (SetVS_t)v;
        void* c = PatchVtable(*out, 94, (void*)hkSetVSConstF); if (c) oSetVSConstF = (SetVSConstF_t)c;
        void* d1 = PatchVtable(*out, 81, (void*)hkDrawP);    if (d1) oDrawP    = (DrawP_t)d1;
        void* d2 = PatchVtable(*out, 82, (void*)hkDrawIP);   if (d2) oDrawIP   = (DrawIP_t)d2;
        void* d3 = PatchVtable(*out, 83, (void*)hkDrawPUP);  if (d3) oDrawPUP  = (DrawPUP_t)d3;
        void* d4 = PatchVtable(*out, 84, (void*)hkDrawIPUP); if (d4) oDrawIPUP = (DrawIPUP_t)d4;
        D3DCAPS9 caps = {}; if (SUCCEEDED((*out)->GetDeviceCaps(&caps))) g_vsMaxConst = (int)caps.MaxVertexShaderConst;
        Log("GPU vertex shader constants: %d", g_vsMaxConst);
        g_c95dev = *out; RCVR_SetC95(g_c95);
        VR_OnDeviceCreated(*out);
        VR_Init();
        void* gb = PatchVtable(*out, 18, (void*)hkGetBackBuffer); if (gb) oGetBackBuffer = (GetBackBuffer_t)gb;
        if (oGetBackBuffer) VbbCreate(*out, pp);            // (Headset resolution: after VR_Init - only with VR running)
    }
    return hr;
}

// ============================================================ entry point used by the built-in d3d8to9
// d3d8to9.cpp is compiled with -DDirect3DCreate9=RCVR_Direct3DCreate9, so the game's
// Direct3DCreate8 -> d3d8to9 -> here -> the real system d3d9.dll.
extern "C" IDirect3D9* WINAPI RCVR_Direct3DCreate9(UINT sdk)
{
    IDirect3D9* d3d = nullptr;
    if (g_cfg.enabled && g_cfg.gpuShare) {
        // GPU frame sharing needs a Direct3D 9Ex device (Windows Vista and later)
        auto ex = RealProc<HRESULT (WINAPI*)(UINT, IDirect3D9Ex**)>("Direct3DCreate9Ex");
        IDirect3D9Ex* d3dEx = nullptr;
        if (ex && SUCCEEDED(ex(sdk, &d3dEx)) && d3dEx) {
            d3d = d3dEx;
            Log("Direct3DCreate9Ex (via d3d8to9) -> %p", d3d);
        } else Log("GPU frame sharing: Direct3D 9Ex isn't available - the eyes go to SteamVR through system memory");
    }
    if (!d3d) {
        auto real = RealProc<IDirect3D9* (WINAPI*)(UINT)>("Direct3DCreate9");
        if (!real) return nullptr;
        d3d = real(sdk);
        Log("Direct3DCreate9 (via d3d8to9) -> %p", d3d);
    }
    if (d3d && g_cfg.enabled) {
        Art_Start();                                     // the game's own models and textures RCVR draws with (art.cpp)
        void* p = PatchVtable(d3d, 16, (void*)hkCreateDevice);
        if (p) oCreateDevice = (CreateDevice_t)p;
        static bool ueHooked = false;
        if (!ueHooked) ueHooked = UE2_InstallHooks();   // Core.dll is loaded by the time the renderer starts
    }
    return d3d;
}

// ============================================================ crash reports
// A vectored exception handler sees a crash before the game's own handler: it writes where it happened (module +
// offset, the address it touched, the registers, return addresses on the stack) and what RCVR was doing into
// rcvr.log. Probes that fault on purpose (IsBadReadPtr, inside kernel32/kernelbase) are left alone. When the game
// then exits, its own log (with its crash history) is copied to SWRepublicCommando_crash.log.
void Motion_CrashState(char* buf, int n);
static volatile LONG g_crashReports = 0, g_inCrashVEH = 0;
static uintptr_t g_crashSeen[24];                 // fault addresses already reported (a handled one repeating isn't news)
static bool ModuleOf(const void* a, char* name, int n, uintptr_t& off)
{
    HMODULE m = nullptr;
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)a, &m) || !m) return false;
    char full[MAX_PATH] = "";
    GetModuleFileNameA(m, full, MAX_PATH);
    const char* b = strrchr(full, '\\');
    snprintf(name, n, "%s", b ? b + 1 : full);
    off = (uintptr_t)a - (uintptr_t)m;
    return true;
}
static bool IsCode(const void* a)
{
    MEMORY_BASIC_INFORMATION mi;
    if (!VirtualQuery(a, &mi, sizeof(mi)) || mi.State != MEM_COMMIT) return false;
    return (mi.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) != 0;
}
static LONG CALLBACK CrashVEH(EXCEPTION_POINTERS* ep)
{
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    bool fatal = code == EXCEPTION_ACCESS_VIOLATION || code == EXCEPTION_ILLEGAL_INSTRUCTION || code == EXCEPTION_PRIV_INSTRUCTION ||
                 code == EXCEPTION_INT_DIVIDE_BY_ZERO || code == EXCEPTION_ARRAY_BOUNDS_EXCEEDED ||   /* (no stack left to report a stack overflow) */
                 code == EXCEPTION_DATATYPE_MISALIGNMENT || code == 0xC0000374 /*heap corruption*/ || code == 0xC0000409 /*stack overrun*/;
    if (!fatal || g_crashReports >= 24) return EXCEPTION_CONTINUE_SEARCH;
    void* at = ep->ExceptionRecord->ExceptionAddress;
    for (LONG i = 0; i < g_crashReports; ++i) if (g_crashSeen[i] == (uintptr_t)at) return EXCEPTION_CONTINUE_SEARCH;
    char mod[64] = "?"; uintptr_t off = 0;
    ModuleOf(at, mod, sizeof(mod), off);
    if (code == EXCEPTION_ACCESS_VIOLATION && (!_stricmp(mod, "kernelbase.dll") || !_stricmp(mod, "kernel32.dll")))
        return EXCEPTION_CONTINUE_SEARCH;                     // IsBadReadPtr's probes
    if (InterlockedExchange(&g_inCrashVEH, 1)) return EXCEPTION_CONTINUE_SEARCH;
    { LONG i = InterlockedIncrement(&g_crashReports) - 1; if (i >= 0 && i < 24) g_crashSeen[i] = (uintptr_t)at; }
    const CONTEXT* c = ep->ContextRecord;
    const char* what = code == EXCEPTION_ACCESS_VIOLATION ? "access violation" : code == EXCEPTION_INT_DIVIDE_BY_ZERO ? "divide by zero" : code == 0xC0000374 ? "heap corruption" : "exception";
    char acc[96] = "";
    if (code == EXCEPTION_ACCESS_VIOLATION && ep->ExceptionRecord->NumberParameters >= 2) {
        ULONG_PTR k = ep->ExceptionRecord->ExceptionInformation[0];
        snprintf(acc, sizeof(acc), " - %s address %08X", k == 0 ? "reading" : k == 1 ? "writing" : "executing", (unsigned)ep->ExceptionRecord->ExceptionInformation[1]);
    }
    Log("==== CRASH? %s (code %08X) in %s+0x%X (%08X)%s, thread %u", what, (unsigned)code, mod, (unsigned)off, (unsigned)(uintptr_t)at, acc, (unsigned)GetCurrentThreadId());
    Log("     EAX %08X EBX %08X ECX %08X EDX %08X ESI %08X EDI %08X EBP %08X ESP %08X",
        (unsigned)c->Eax, (unsigned)c->Ebx, (unsigned)c->Ecx, (unsigned)c->Edx, (unsigned)c->Esi, (unsigned)c->Edi, (unsigned)c->Ebp, (unsigned)c->Esp);
    char st[512]; Motion_CrashState(st, sizeof(st));
    Log("     RCVR state: %s", st);
    // return addresses on the stack (anything pointing into a module's code)
    const uintptr_t* sp = (const uintptr_t*)c->Esp;
    char line[1024]; int len = 0, found = 0;
    for (int i = 0; i < 1024 && found < 28; ++i) {
        if (IsBadReadPtr(sp + i, 4)) break;
        uintptr_t v = sp[i];
        if (v < 0x10000 || !IsCode((const void*)v)) continue;
        char m2[64]; uintptr_t o2;
        if (!ModuleOf((const void*)v, m2, sizeof(m2), o2)) continue;
        len += snprintf(line + len, sizeof(line) - len, " %s+0x%X", m2, (unsigned)o2);
        ++found;
        if (len > 860) { Log("     stack:%s", line); len = 0; line[0] = 0; }
    }
    if (len) Log("     stack:%s", line);
    InterlockedExchange(&g_inCrashVEH, 0);
    return EXCEPTION_CONTINUE_SEARCH;                         // the game's own handler takes it from here
}

// ============================================================ DllMain
BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH) {
        g_self = inst;
        DisableThreadLibraryCalls(inst);
        GetModuleFileNameA(inst, g_dir, MAX_PATH);
        char* slash = strrchr(g_dir, '\\');
        if (slash) slash[1] = 0;
        // The game exe runs from System\SSE or System\NONSSE; keep rcvr.ini and rcvr.log in System.
        size_t n = strlen(g_dir);
        if ((n > 5 && _stricmp(g_dir + n - 5, "\\SSE\\") == 0) || (n > 8 && _stricmp(g_dir + n - 8, "\\NONSSE\\") == 0)) {
            g_dir[n - 1] = 0;
            char* up = strrchr(g_dir, '\\');
            if (up) up[1] = 0;
        }
        char ini[MAX_PATH];
        snprintf(ini, sizeof(ini), "%srcvr.ini", g_dir);
        Log("RCVR %s (built %s) loaded from %s", RCVR_VERSION, __DATE__, g_dir);
        g_veh = AddVectoredExceptionHandler(1, CrashVEH);
        strcpy(g_iniPath, ini);
        LoadConfig(ini);
    } else if (reason == DLL_PROCESS_DETACH) {
        if (g_crashReports > 0) {                                 // keep the game's own log of it too
            char src[MAX_PATH], dst[MAX_PATH];
            snprintf(src, sizeof(src), "%sSWRepublicCommando.log", g_dir);
            snprintf(dst, sizeof(dst), "%sSWRepublicCommando_crash.log", g_dir);
            CopyFileA(src, dst, FALSE);
            Log("Exiting after a crash report - the game's log copied to SWRepublicCommando_crash.log");
        }
        if (g_veh) { RemoveVectoredExceptionHandler(g_veh); g_veh = nullptr; }   // the game's own exit isn't ours to report
        g_logClosed = true;
        if (g_log) { fclose(g_log); g_log = nullptr; }
        // Deliberately not calling VR_Shutdown()/FreeLibrary here: unsafe under the loader lock.
    }
    return TRUE;
}
