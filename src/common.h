// RCVR - VR mod for Star Wars: Republic Commando (Unreal Engine 2, 32-bit)
// Shared declarations.
#pragma once

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d9.h>
#include <stdint.h>

// This build's number: the first line of rcvr.log and the RCVR menu's settings page show it.
#define RCVR_VERSION "v171"

// ---------------------------------------------------------------- logging
void Log(const char* fmt, ...);
float RCVR_ParseFloat(const char* s, float d);     // main.cpp: a number from rcvr.ini ("" or no number: d)

// ---------------------------------------------------------------- config
struct Config {
    bool  enabled            = true;   // master switch (false = plain pass-through d3d9)
    int   stereoMode         = 2;      // 2 = both eyes every frame (engine draws twice), 1 = alternating eyes, 0 = mono
    bool  positionalTracking = true;   // apply HMD translation to the camera
    bool  useGamePitch       = false;  // false: head alone controls pitch (comfortable); true: mouse pitch tilts the world
    bool  invertRoll         = false;  // flip if the horizon rolls the wrong way when you tilt your head
    bool  invertPosition     = false;  // diagnostic: flip head-movement direction
    float worldScale         = 95.0f;  // Unreal units per real-world metre (Republic Commando: guns measure ~95 units per metre)
    float worldSize          = 100.0f; // percent: >100 the world feels bigger (you are smaller), <100 smaller
    bool  swapEyes           = false;  // test: render each eye from the other eye's position
    float ipdScale           = 1.0f;   // multiplier on the headset IPD (stereo strength)
    bool  exactProjection    = false;   // render each eye with the headset's exact frustum, filling the whole image (ignores ViewTrim)
    float viewTrim           = 1.0f;   // image magnification in the headset: >1 zoom in, <1 zoom out (Home/End adjust live)
    float renderScale        = 1.0f;   // "Headset resolution": the game draws each eye this many times its back buffer's size (1-5)
    float gameFov            = 0.0f;   // 0 = auto-detect from the game's projection matrix; otherwise horizontal FOV in degrees
    float forceFov           = -1.0f;  // <0 = automatic (widen the game FOV to cover the headset), 0 = leave alone, >0 = this horizontal FOV
    // Keys avoid the game's own bindings (F8 = spectator, F9 = quickload, PgUp/PgDn = turn, Home/End = center view).
    int   recenterKey        = VK_F6;      // re-zero head yaw and position
    int   toggleKey          = VK_SCROLL;  // Scroll Lock: head tracking on/off
    int   screenKey          = VK_F10;     // cycle virtual screen: auto -> always screen -> always VR
    int   stereoKey          = VK_F11;     // cycle stereo mode: both eyes -> mono -> alternating
    int   menuKey            = VK_ADD;     // numpad +  : RCVR settings menu in the headset
    bool  stickWeaponSwitch  = false;   // right stick up/down switches weapons (off = only holsters / the game's keys)
    bool  multiThread        = false;  // multi-threaded VR output: eye uploads + SteamVR hand-over/wait on their own thread
    bool  gpuShare           = true;   // GPU frame sharing: the game's device is Direct3D 9Ex and each eye goes to SteamVR on the GPU
    bool  gpuShareWait       = false;  // (diagnostic) also wait on the CPU for every eye's copy to finish before handing it over
    bool  lockToRefresh      = false;  // (experimental) at most one frame per headset vsync - halves the frame rate over Link
    bool  monitorLimit       = true;   // (v168) fullscreen on a monitor slower than the headset: fewer pictures go to the monitor, so it can't hold the headset back
    bool  screenPace         = true;   // the virtual screen (menus) at RCVR's own steady pace, the headset's refresh; SteamVR's
                                       // frame hand-over and wait run on their own thread then
    bool  laserPointer       = true;   // a laser from the controller points and clicks in menus (the RCVR menu and the game's own)
    int   weaponMenuKey      = VK_OEM_MINUS; // - (main keyboard): the weapon spawner page of that menu
    int   scaleUpKey         = 0;          // WorldScale up/down keys (now in the menu; 0 = none)
    int   scaleDownKey       = 0;
    int   zoomInKey          = VK_MULTIPLY;// numpad *  : ViewTrim up (zoom in)
    int   zoomOutKey         = VK_DIVIDE;  // numpad /  : ViewTrim down (zoom out)
    int   abKey              = VK_NUMPAD0; // numpad 0  : ViewTrim A/B - true-to-life (1.0) <-> your zoom
    int   posKey             = VK_NUMPAD7; // numpad 7  : head position tracking on/off
    int   invPosKey          = VK_NUMPAD8; // numpad 8  : flip head-position direction (test)
    int   invRollKey         = VK_NUMPAD9; // numpad 9  : flip head-tilt (roll) direction (test)
    // ---- motion controllers
    bool  motionControls     = true;   // hands, aiming and controller input
    bool  leftHanded         = false;  // gun in the left hand
    bool  twoHanded          = true;   // hold left grip near the gun to brace it with both hands
    float twoHandReach       = 100.0f; // % of how far from the gun the other hand takes hold of it, and strays before it lets go
    bool  twoHandKeep        = false;  // the other hand keeps hold of the gun until its grip is let go, however far it strays
    float aimPitch           = 0.0f;   // extra barrel pitch (degrees) on top of the controller's aim pose
    bool  aimFollowsGun      = true;   // the aim turns with the gun's own calibration (F12): shots go down the barrel you see
    float boltHide           = 100.0f; // your laser bolts hidden until this far out of the muzzle, % of how far their streak reaches; 0 = off
    bool  shotsDownBarrel    = true;   // the game's own shots turned straight down the barrel (it aims them at what your eye's line hits)
    bool  boltFullSpeed      = true;   // your laser bolts sent off at their full speed (they start slow and speed up: as you strafe they fell back)
    bool  boltFromGun        = true;   // as you move, each bolt drawn leaving the gun you hold, easing onto its own path (drawing only)
    bool  visionBlur         = false;  // the vision modes' blurred picture (low-light, incapacitated, zoom): 0 = the sharp one in VR, 1 = the
                                       // game's blur, made from each eye's own picture (in the game's own order it was the other eye's)
    float aimConvergence     = 1000.f; // Unreal units: shots from the eye cross the barrel line at this distance (fallback)
    float muzzleForward      = 30.0f;  // Unreal units from the hand to the muzzle along the barrel
    bool  snapTurn           = true;   // right stick: snap turn (else smooth)
    float snapAngle          = 30.0f;  // degrees
    float smoothTurnSpeed    = 120.0f; // degrees per second
    int   moveRelativeTo     = 0;      // 0 = where you look, 1 = left controller direction
    float gripForward        = 20.0f;  // default weapon grip position in the weapon mesh (units): forward
    float gripRight          = 7.0f;   //   right
    float gripUp             = -10.0f; //   up
    int   calibKey           = VK_F12; // weapon calibration mode
    bool  haptics            = true;   // controller vibration when firing (and all the others: off = none at all)
    bool  hapticJump         = true;   // ...a kick as you jump, a thud as you land (harder the further you fell)
    bool  hapticHits         = true;   // ...a tick in the gun hand when your shot hits an enemy, two for a kill
    bool  hapticExplosions   = true;   // ...explosions near you, harder and longer the nearer
    bool  hapticFootsteps    = false;  // ...a light tap at each step, alternate hands, harder running
    float hapticStrength     = 1.0f;   // ...those four's strength (x)
    float moveSpeed          = 1.0f;   // left-stick movement strength multiplier
    bool  crosshair          = true;   // draw a crosshair where the gun points
    bool  hideGameCrosshair  = true;   // hide the game's head-centred crosshair
    float crosshairSize      = 1.0f;   // crosshair size multiplier
    float hudFov             = 55.0f;  // degrees the game's flat HUD is fitted into (0 = leave it as the game draws it)
    float visorFov           = 100.0f; // (v160) the game's 3D visor (GameVisor=1, its Visor option on): sized so its HUD spans this
                                       // many degrees (84 = its own size, 0 = its own size). Before v160 HudFov sized it too: at
                                       // 55 the whole visor came out at about half its size, its rim round the middle of the view
    float visorHeight        = 1.0f;   // vertical scale factor for the 3D helmet visor (~1.35-1.38 covers taller Quest 3 vertical FOV)
    float hudUp              = 0.0f;   // degrees the fitted HUD is raised (+) or lowered (-)
    bool  hud3D              = false;  // the HUD and the game's 3D visor at a distance of their own: each eye its own view (off: both eyes alike)
    float hudDistance        = 0.6f;   // ...metres off the HUD's readouts show
    float helmetDistance     = 0.15f;  // ...and the 3D visor's own frame
    float hudWidth           = 100.0f; // % of the HUD's own width: less pulls its left and right sides in towards the middle
    float visorHud           = 80.0f;  // (v169) % of their own size, the readouts on the game's 3D visor (its frame stays where it is)
    float squadHudInset      = 0.0f;   // % of HUD width to shift the bottom-left squad member panel inward toward center (e.g. 6-10 on wide-FOV headsets)
    bool  fixVisorIcons      = true;   // keep world-space marker icons un-squashed, fix RCHDEngine scaler window lookup, and remap RCR CloneVisorIcons squad icons
    bool  hands              = true;   // draw gloves on both controllers
    bool  showBody           = false;  // experimental: your whole commando body under you (head hidden; arms into your gloves)
    int   bodyHands          = 1;      // full body's hands: 1 its own (the guns sized to fit them), 2 its own (guns sized
                                       // to your real hand), 0 your gloves (its own shrunk away inside them)
    bool  bodyArmHinge       = true;   // full body: its arms turned keeping the elbow's hinge (off: the shortest turn from the
                                       // game's own pose - the elbow armour could swing round the arm)
    int   bodyArmStretch     = 25;     // full body: how much longer than its own an arm may be made to reach your hand
                                       // (percent: 0, 10 or 25; its own hands, or the gloves off - 0: they may fall short)
    int   bodyPads           = 1;      // full body's shoulder pads: 1 a little lower, further out and back (out of your face,
                                       // never hidden), 0 where the commando has them, 2 hidden
    bool  physicalCrouch     = true;   // crouch for real: get your head this far below where you recentred and the game crouches
    float crouchDepth        = 0.40f;  //   (metres; it stands back up 10 cm above that)
    float bodyBack           = 0.09f;  // full body: its neck this far behind your eyes (metres, in your head's frame)
    float neckDrop           = 0.17f;  // ...and this far below them
    float bodyCalSpan        = 0.0f;   // body calibration (T-pose): your wrist-to-wrist span (metres; 0 = not calibrated)
    float bodyCalEye         = 0.0f;   // ...and your eyes' height above your room's floor, standing (metres; 0 = unknown)
    bool  realHeight         = true;   // calibrated: you see from your own height (and crouching for real goes by it)
    int   bodySkin           = 1;      // full body's armour: 1 Boss (RC-1138), 2 Fixer, 3 Scorch, 4 Sev, 5 plain white, 0 the game's own
    bool  bodyArms           = true;
    bool  forearmsOnly       = false;  // show just the commando's forearms + hands (rest of the body hidden)
    bool  bodyGunGrip        = true;   // gun hand takes the game's own grip on the gun   // body's arms follow the controllers (gloves hidden)
    float wristBack          = 0.07f;  // metres from the glove centre back to the wrist   // metres to slide the body back from under the eyes
    bool  thirdPersonWeapon  = true;   // hold the weapon's third-person model (no arms) instead of the first-person arms+gun
    bool  thirdPersonMove    = true;   // move the 3P model with SetLocation/SetRotation while drawing (0 = memory writes only)
    float thirdPersonScale   = 0.45f;   // default size of third-person weapon models in the hand
    float gunSize            = 1.0f;    // every gun in your hands and holsters this many times its own size
    float handScale          = 1.0f;   // glove size
    bool  commandoGloves     = true;
    bool  hideFrameFx        = true;   // skip full-screen frame-copy effects (they break in VR: the black square)
    bool  screenTint         = true;   // the game's screen colour (white-outs, tints, black-outs: ColorAdd / ColorMultiply) in the headset
    bool  gameVisor          = true;   // the game's Visor ("Helmet") option kept in VR: its 3D visor, put on each eye (v145),
                                       // at the headset's field (v146); off = its HUD drawn flat in the middle of the view
                                       // whatever the option says (the default v140-v146)
    bool  nightVision        = true;   // the helmet's low-light mode drawn as the game draws it (black and white, grain, visor)
    bool  nightVisionVisor   = true;   // ...framed by the visor's window, as in the game
    float nightVisionGrain   = 1.0f;   // ...its film grain x the game's
    float nightVisionBright  = 1.0f;   // ...its brightness x the game's
    bool  ammoCounter        = true;
    bool  actionAnims        = false;  // the game's first-person arms doing an action (squad orders, hacking, charges, bacta)
                                       // (off: hidden - your own hands and body stay)
    bool  handSignals        = false;  // squad orders by hand signal: hold the off hand's Y and sign; Y twice = Secure
                                       // Position; Y + B = pause (off: Y is the pause menu, as before)
    float signPushSpeed      = 0.9f;   // ...Search & Destroy (two pushes forward): each at least this fast (m/s)
    float signPushCm         = 7.0f;   // ...and at least this far (cm)
    float signDropCm         = 18.0f;  // ...Form Up: the hand lowered at least this far (cm)...
    float signHighCm         = 25.0f;  // ...from no lower than this far below your eyes (cm)
    float signCircleDeg      = 270.0f; // ...Recall: a level circle (a lasso), at least this many degrees round, either way
    float signDoubleTapSec   = 0.4f;   // ...Secure Position: Y's second tap within this long of the first (s)
    bool  signDump           = false;  // ...each sign's hand path written to rcvr_signs.csv (for tuning; a new file each run)
    bool  orderKeepsGun      = true;   // squad orders from RCVR (signs, sticks, X on a squad marker) skip the game's
                                       // hand-signal animation, which puts the gun away for 1.5 s (off: as the game does it)
    bool  turrets            = true;   // turrets in VR: the gun drawn, taken in your hands and turned by them; your seat fixed
    float turretSpeed        = 1.5f;   // ...how fast it can follow your hands, x the game's own turning speed (0.25 - 4)
    bool  turretBody         = false;  // ...the full body drawn while you stand at one (off: only your gloves; never sitting)
    bool  gunshipBall        = true;   // the gunship's ball turret: you sit inside it, its frame and glass round you
    bool  atteFirstPerson    = true;   // the AT-TE's cannon: the game's own first-person view of it, the cannon turned to
                                       // where you aim (off: shown and taken in your hands, like the other turrets)
    int   atteAim            = 0;      // ...aimed by: 0 your head (where you look), 1 your gun hand (where it points)
    float atteViewUp         = 0.15f;  // ...your eyes over the game's eye, metres (-0.3 - 0.6): up = the cannon lower in view
                                       // (off: hidden, your eyes at the game's eye - as the game's own view has it)
    bool  dualPistols        = true;   // DC-15s: a second pistol in the left hand (left trigger fires it, no grenades)   // show the weapon's own ammo counter on the gun in your hand
    bool  physicalReload     = true;   // DC-17m: eject the power cell (B), take a new one from your chest, push it into the well
    bool  blasterChargingHandle = false;// DC-17m blaster: when empty, left-side charging handle locks forward; pull back with grip after reload to fire
    bool  reloadFirst        = true;   // ...while the gun needs reloading, your free hand's squeeze at your chest takes a new
                                       // one even on a grenade (off: the grenade under your hand comes first)
    float magHoldFwd = 0.045f, magHoldIn = 0.030f, magHoldUp = 0.040f;   // metres: the cell in the free hand (forward, palm side, index side)
    float magHoldTilt        = 15.0f;  // degrees the cell leans forward out of the fist
    int   cellBlaster        = 60;     // shots in a DC-17m blaster power cell (0 = the game's class default)
    int   cellSniper         = 5;      // shots in a DC-17m sniper cell
    char  sndEject[96]  = "GEN_Sound.Foley_Movement.fol_GEN_sniperReloadSeq_02";
    char  sndGrab[96]   = "GEN_Sound.Foley_Movement.fol_GEN_wepGrab_01";
    char  sndEngage[96] = "GEN_Sound.Foley_Movement.fol_GEN_sniperReloadSeq_01";
    char  sndSeat[96]   = "GEN_Sound.Foley_Movement.fol_GEN_sniperReloadSeq_04";
    char  sndDry[96]    = "GEN_Sound.Weapons.wep_GEN_empty_01";
    char  sndDrop[96]   = "GEN_Sound.Impacts_Explos.imp_GEN_grenadeBounce_01";
    char  sndNoMag[96]  = "GEN_Sound.Interface.int_GEN_selGrnEmpty_01";
    char  sndRoundEngage[96] = "GEN_Sound.Foley_Movement.fol_GEN_sniperReloadSeq_03";   // anti-armour round enters the tube
    char  sndRoundSeat[96]   = "GEN_Sound.Foley_Movement.fol_GEN_sniperReloadSeq_04";   // ...and locks home
    float smgReloadVolume    = 1.0f;   // the Trandoshan SMG's reload sounds (cut from its one recording) x the game's sound volume
    float sgPumpVolume       = 1.0f;   // the Trandoshan shotgun's pump (its one recording cut in two) x the game's sound volume
    float ccReloadVolume     = 1.0f;   // the concussion rifle's reload sounds cut from their recordings x the game's sound volume
    float bcReloadVolume     = 1.0f;   // ...and the bowcaster's
    bool  bcChargedShot      = true;   // bowcaster: hold the trigger to charge its skewer bolt without the game's zoom
    int   rlSpareDrums       = 1;      // Wookiee rocket launcher: spare 5-rocket drums it holds besides its own (0-4;
                                       // 0 = the game's own: none - its drum's 5 rockets are all it holds)
    float roundHoldFwd       = 0.0f;   // metres: slide the anti-armour round in your fingers forward (+) / back (-)
    bool  holsters           = true;   // weapons live on your body: grab them with the gun hand's grip (pistol on the hip,
                                       // DC-17m over the shoulder, a picked-up weapon over the other shoulder)
    bool  reviveHolster      = false;  // bacta revive tool hangs on the back of the gun-hand hip: grab manually, right trigger revives
    float holsterReviveBack  = 0.14f;  // metres behind headset (body frame)
    float holsterReviveSide  = 0.16f;  // metres toward gun-hand side
    float holsterReviveDown  = 0.58f;  // metres below headset
    bool  shoulderGripCycle  = false;  // reach over gun-hand shoulder and hold grip to cycle equipped weapon / DC-17m mode (fallback)
    float shoulderCycleHold  = 1.5f;   // seconds holding grip at gun-hand shoulder before cycling weapon
    int   gripMode           = 0;      // 0 = hold the grip to keep the gun, 1 = squeeze once to grab, again to let go
    bool  fastSwap           = true;   // skip the game's put-away / draw animations when you take a gun
    bool  pickupToHand       = true;   // (v161) a gun you pick up with a gun in your hand comes into your hand (the game is asked to
                                       // switch to it); off: it goes onto your back, as before v161 - and as it does for an empty hand
    bool  backEitherHand     = true;   // (v161) the gun on your back comes out for your other hand's squeeze there too (into your
                                       // gun hand); off: only the gun hand takes it, as before v161
    float holsterHipFwd = 0.05f, holsterHipSide = 0.20f, holsterHipDown = 0.60f;          // metres from your headset
    float holsterShBack = 0.12f, holsterShSide = 0.17f, holsterShDown = 0.15f;            // (body frame: forward, side, down)
    float holsterRadius      = 0.16f;  // metres: how close the hand must be (shoulders 1.25x; the empty gun hand 1.5x)
    char  sndHolster[96] = "GEN_Sound.Foley_Movement.fol_GEN_wepGrab_02";
    bool  physicalAttachments = true;  // DC-17m: the sniper / anti-armour modules (and the blaster barrel) hang on your chest -
                                       // push one onto the bare core to switch mode, take it off to change again (needs Holsters)
    float chestFwd           = 0.15f;  // metres in front of your neck (the modules' middle)
    float chestSniperSide    = 0.02f, chestSniperDown = 0.45f;   // metres to the side (towards the free hand) / below your neck
    float chestAASide        = 0.16f, chestAADown     = 0.555f;  // (below the barrel)
    bool  blasterBarrel      = true;   // the blaster barrel is an attachment too: off the gun, the bare DC-17 core doesn't fire
    float chestBlSide        = 0.16f, chestBlDown     = 0.235f;  // where the barrel hangs (high, where your hand leaves the gun)
    float chestSniperFwd     = 0.15f, chestAAFwd      = 0.15f, chestBlFwd = 0.15f;   // each one's own forward (ini: chestFwd)
    bool  placeModules       = false;  // (menu, not saved) let go of an attachment and it hangs right there from now on
    float moduleRadius       = 0.05f;  // metres: how close to a module the free hand must be to take it
    float attachStroke       = 0.10f;  // metres a module slides along the gun before it locks
    char  sndAttachEngage[96]  = "GEN_Sound.Foley_Movement.fol_GEN_sniperReloadSeq_01";   // a module catches the gun's rail
    char  sndAttachLock[96]    = "GEN_Sound.Foley_Movement.fol_GEN_sniperReloadSeq_05";   // ...and locks on
    char  sndAttachRelease[96] = "GEN_Sound.Foley_Movement.fol_GEN_sniperReloadSeq_02";   // pulled off the gun
    bool  physicalGrenades   = true;   // grenades hang on your chest (gun-hand side): take one with an empty hand,
                                       // pull its trigger to arm it, let go to throw it with your hand's speed
    bool  grenadeArmTrigger  = true;   // 1 = the trigger arms it (let go unarmed: it goes back); 0 = every let-go throws
    bool  grenadeCook        = false;  // the fuse starts when you arm it (hold it too long and it goes off in your hand)
    bool  grenadeButton      = true;   // left trigger with nothing in that hand: the game's own grenade throw
    float grenadeThrowScale  = 2.0f;   // throw speed = hand speed x this (a controller weighs nothing)
    float grenadeSide        = 0.15f, grenadeDown = 0.30f;   // metres from the base of your neck: towards the gun hand / down
    float grenadeSpacing     = 0.10f;  // metres between the four grenade spots (2 x 2)
    float grenadeRadius      = 0.07f;  // metres: how close the hand must be to a grenade to take it
    char  sndGrenArm[96]   = "GEN_Sound.Interface.int_GEN_ProxMineArm_01";
    char  sndGrenThrow[96] = "GEN_Sound.Weapons.wep_GEN_grenadeThrow_01";
    bool  scavGrab           = true;   // a scavenger droid on your face is drawn there: squeeze a grip on it to tear it off,
                                       // then stab it, shoot it or throw it
    bool  scavDig            = true;   // ...and it digs at your visor: rears back, slams into the glass and grinds there
    bool  scavDrillView      = true;   // ...shown as the game's own close-up (clamped over your visor, drilling at the glass)
    float scavVisorDist      = 0.17f;  // metres from your eyes to that close-up's drill bit (its claws are 2/3 of that away:
                                       // kept beyond the game's near clipping plane, 10.5 cm, or they're cut off)
    float scavFaceDist       = 0.12f;  // metres from your eyes to the snout of a droid on your face (beyond the near plane)
    float scavGrabRadius     = 0.25f;  // metres: how close a hand must be to the droid on your face to take it
    float scavThrowSpeed     = 1.5f;   // m/s hand speed as you let go that counts as a throw (slower: it's dropped)
    float scavThrowScale     = 2.0f;   // throw speed = hand speed x this
    bool  sgPumpLock         = false;  // the shotgun's pump stays locked while there's a live shell in the chamber
    float flickerLights      = 30.0f;  // lamps the game flickers: how far their light swings, percent (slowly, the same for both eyes)
    bool  scope              = true;   // DC-17m sniper: put your eye to the scope for a live magnified view through it
    bool  animatedGuns       = true;   // elite beam: hold its first-person model, animated as in the game (no arms)
    float scopeEyeDist       = 0.30f;  // metres: the view comes on when an eye is this close behind the eyepiece
    float scopeField         = 20.0f;  // degrees: how wide the clear circle looks through the eyepiece
    float scopeZoom1         = 0.0f;   // magnifications (0 = from the game's two sniper zoom levels)
    float scopeZoom2         = 0.0f;
    float scopeReticle       = 1.0f;   // reticle size
    float cullFov            = 85.0f;  // degrees: actors are culled as at this view angle (the game's own), not the wider
                                       // VR view that pulled cull distances in (0 = leave the game's culling alone)
    int   scopeRes           = 1024;   // pixels across the scope's image
    int   scopeEvery         = 1;      // 1 = the scope view is redrawn every frame, 2 = every other frame (faster)
    bool  physicalMelee      = true;   // swing / punch to melee (instant, in the direction you strike)
    float meleeSpeed         = 2.0f;   // m/s hand speed that counts as a strike
    bool  meleeGunBash       = true;   // a hard swing of the gun hand also strikes
    bool  meleeNeedsFist     = false;  // free hand must be squeezed (grip) to strike
    bool  meleeAssist        = true;   // lean the strike onto the enemy the game would pick   // the game's own commando glove model (off = simple built-in gloves)
    bool  gunGripHand        = true;   // gun hand uses the game's hand-round-the-gun pose
    float hgFwd = 0.0f, hgUp = 0.0f, hgSide = 0.0f;         // metres: fine-tune the commando hand on the gun
    float supportUp          = 0.0f;   // metres: support hand on the gun, above (+) / below (-) the gun hand's height
    float supportSide        = 0.0f;  // metres: support hand left (-) / right (+) of the barrel
    float handOffsetFwd      = -0.02f; // metres: glove position relative to the controller (forward)
    float handOffsetOut      = 0.0f;   //   outward (back of hand)
    float handOffsetUp       = -0.015f;//   up
    float handPitch = 0, handYaw = 0, handRoll = 0;   // glove rotation trims (degrees)
    // game keys pressed for controller buttons (Unreal key codes = the game's default bindings; left at those, each
    // follows the player's own binding of its action - bindings.cpp)
    int   keyFire = 0x01, keyAltFire = 'E', keyJump = 0x20, keyReload = 'R', keyGrenade = 0x02,
          keyUse = 'F', keyMenu = 0x1B, keyHeadlamp = 'X', keyCrouch = 'C';
    float screenDistance     = 2.5f;   // metres to the virtual screen (menus)
    float screenWidth        = 3.0f;   // metres wide
    bool  moddedAssetCompat  = true;   // RCR / HD-mod asset fallbacks (LOD0 display, Clip-bone cell match, hi-poly round, section-box gun parts)
};
extern Config g_cfg;
void LoadConfig(const char* iniPath);
// bindings.cpp: the other keys RCVR presses (the game's defaults: Shift, F1-F4, the mouse wheel), and the check - every
// two seconds, from the game's thread - that moves each key with the player's own binding of its action (true: moved)
extern int g_keyWalk, g_keyOrder[4], g_keyNextWeapon, g_keyPrevWeapon;
bool Bindings_Update();

// ---------------------------------------------------------------- UE2 types (match engine layout)
struct FVector  { float X, Y, Z; };
struct FRotator { int32_t Pitch, Yaw, Roll; };   // 65536 units == 360 degrees

// Parameters of the UnrealScript event PlayerController.PlayerCalcView
//   event PlayerCalcView(out Actor ViewActor, out vector CameraLocation, out rotator CameraRotation)
struct PlayerCalcView_Parms {
    void*    ViewActor;
    FVector  CameraLocation;
    FRotator CameraRotation;
};

// ---------------------------------------------------------------- modules
bool UE2_InstallHooks();                        // ue2.cpp
bool UE2_IsLive(void* obj);                     // obj is a UObject the engine still has (not freed by garbage collection)
bool UE2_CallWithString(void* obj, const char* fn, const char* str);   // script function taking one string
unsigned UE2_ObjectsGen();                      // changes whenever the engine frees objects (a level unloading)
void Motion_OnObjectsFreed();                   // motion.cpp: the engine is about to free the old level's objects
bool VR_Init();                                 // vr.cpp
void VR_Shutdown();
bool VR_IsActive();                             // VR running and head tracking on
bool VR_Ready();                                // VR running
float VR_HeadsetHz();                           // the headset's refresh rate (0: not known)
bool VR_HeadsetInUse(const char** level = nullptr);   // vr.cpp (v158): false only when SteamVR says the headset is idle / in standby
bool VR_InputAvailable();                       // vr.cpp (v158): false while SteamVR gives the controllers to something else
void RCVR_BringGameToFront(const char* why);    // motion.cpp (v158): the game's window to the front, for a click or button meant for it
void VR_ApplyToCamera(FVector& loc, FRotator& rot);   // called from the PlayerCalcView hook
bool VR_OnPresent(IDirect3DDevice9* dev);             // before the real Present; false = skip it
void VR_OnDeviceCreated(IDirect3DDevice9* dev);
bool VR_WantDual();                                   // render both eyes this frame (Draw hook)
void VR_DualBegin();
void VR_DualSetEye(int eye);
void VR_DualAfterDraw(int eye);
void VR_DualEnd();
void VR_OnDeviceReset();                              // called right before the real Reset
void VR_OnProjection(float m11, float m22, float m34);  // every D3DTS_PROJECTION the game sets
void VR_OnProjectionFull(const D3DMATRIX* m);
bool VR_RemapProjection(D3DMATRIX& m);                // exact per-eye frustum: rewrite a projection the game sets
void VR_NoteVertexShader(bool real);
void VR_OnViewMatrix(const D3DMATRIX* m);             // every D3DTS_VIEW the game sets (stereo check)
float VR_FovToApply();
float VR_TargetFov();                                 // the FOV the headset needs (0 = none)                                // >0: FOV the camera hook should set on the game now
bool VR_GetHeadView(FVector& loc, FRotator& rot);     // head-centre camera of the current frame
bool VR_GetEyeView(FVector& loc, FRotator& rot);      // ...the camera of the eye being drawn now (the game's 3D visor)
void VR_NoteGameView();                               // PlayerCalcView ran (gameplay camera exists)
void VR_NoteMenu();                                   // a focused menu was drawn this frame
bool VR_InScreenMode();                               // true: show the game on a flat virtual screen
bool VR_HudCanvasMap(float W, float H, float& sx, float& sy, float& dy);   // helmet HUD placement
extern char g_iniPath[MAX_PATH];
IDirect3DDevice9* VR_Device();
extern bool g_devEx;                                    // the game's device is Direct3D 9Ex (GPU frame sharing)
bool VR_AdapterLuid(LUID& out);                         // the graphics adapter SteamVR's Direct3D 11 device is on
// A texture we fill ourselves and then only draw with (D3DPOOL_MANAGED on a plain device; on a 9Ex device, filled in
// system memory and moved to the GPU by RCVR_TextureFilled).
HRESULT RCVR_MakeTexture(IDirect3DDevice9* dev, UINT w, UINT h, UINT levels, D3DFORMAT fmt, IDirect3DTexture9** out);
void    RCVR_TextureFilled(IDirect3DDevice9* dev, IDirect3DTexture9** tex);
int   VR_CurrentEye();
float VR_GameFov();                                   // the game's (VR) camera FOV in degrees
// per-eye camera and the game's world projection, for drawing things into the 3D scene
bool  VR_EyeCamera(int eye, float C[3], float F[3], float R[3], float U[3]);
bool  VR_WorldProjection(D3DMATRIX& out);
float VR_HeightOffsetM();                             // metres the eye point is raised/lowered for World size
bool  VR_HeadLocal(float out[3]);                     // the head from where you recentred (metres, recentred frame, before body yaw)
bool  Motion_TurretCamera(FVector& loc);              // on a turret: the view's camera put at your seat on it (PlayerCalcView)
bool  Motion_OnTurret();                              // manning a turret, with its VR controls
unsigned VR_RecenterCount();                          // recentres applied so far
int   Motion_TurretOverlay(void* actor, void** turret, void** base);   // the turret's first-person gun is being drawn: not
                                                      // drawn - the turret (and the AT-TE's walker) drawn instead
bool  UE2_GetBoneLocation(void* actor, const char* bone, FVector& out);   // world space
bool  UE2_GetBoneRotation(void* actor, const char* bone, FRotator& out);
void  UE2_TurretWatch(void* pawn);                    // count the shots (projectiles) this pawn fires (null: stop)
unsigned UE2_TurretShots();

// motion.cpp
bool  Motion_Active();
float Motion_BodyYaw();
bool  Motion_TwoHanded();
void  Motion_SetInputEvent(void* fn);
void  Motion_SetBodyEye(const FVector& eye);
void  Motion_SetHudActor(void* hud);
void  Motion_SetViewActor(void* a);
void  Motion_PumpInput(void* engine, void* viewport);
void  Motion_PlayerTickPre(void* pc, float dt);
void  Motion_PlayerTickPost(void* pc);
bool  Motion_HideMaterial(void* mat);
void  Motion_NoteHudMaterial(void* mat, float a, float b, float c, float d);
bool  Motion_WeaponDraw(void* fpWeapon, const char* cls, void** drawActor, FVector& loc, FRotator& rot, float& fov);
struct HandFrame { bool valid; bool left; float pos[3], X[3], Y[3], Z[3]; float scale; float curlIndex, curlGrip, curlThumb;
                   bool gun; int gunKind; float gunPalm[3], gunF[3], gunR[3], gunU[3]; bool gunSupport;
                   bool  gunMirror;  // the grip hand mirrored (a pistol in the left hand)
                   float gunScale;   // >0: the gun's model shares the game's first-person weapon frame - gunPalm is the
                                     // model origin and the grip hand is drawn in it at this scale (world units per unit)
                   float knife; };   // knife: wrist blade out (0..1)   // gunPalm = bottom of the handle; gunKind 0 rifle, 1 pistol   // gun: the gun hand, with the gun's pose
void  Motion_GetHands(HandFrame out[2], bool force = false);
bool  Hands_WristPose(const HandFrame& h, float pos[3], float fore[3], float back[3], bool gloveOnly = false);   // full body: where that hand's wrist is
float UE2_BodyHand(int side, bool* grip = nullptr);  // >0: the full body drew this hand (0 left, 1 right) itself, its own, in the
                                                      // last frame, at this size (world units per model unit): no glove there
                                                      // (grip: it was round a gun)
float UE2_BodyGunScale();                             // >0: the guns drawn at the size of the body's own hands (BodyHands 1)
float UE2_BodyHandSize(int side);                     // >0: that hand drawn at the body's size this frame (its own hand):
                                                      // world units per model unit
float VR_HeadAbsHeight();                             // your head's height above your room's floor (SteamVR standing space; metres, 0 = unknown)
bool  VR_RealHeightOn();                              // seeing from your own (calibrated) height
float VR_HeadCrouchZ();                               // crouching for real: your head's height relative to standing (metres)
bool  Motion_BodyCalActive();                         // the T-pose body calibration is running (menu page)
bool  Motion_OwnView();                               // you're in your own commando's view (not a scene, a turret, down)
float Motion_AimFacing();                             // 0..1: the pawn's facing (your gun's aim) says where you're going
bool  Motion_InBriefing();                            // the game is briefing you (its Briefing state: you look, it talks)
bool  Motion_BriefingArmsShown();                     // ...with one of the prologue's briefing "weapons" in front of your eyes
                                                      // (the baby's arms, the boy's training helmet, the helmet put on):
                                                      // no gloves or body of your own then (ue2.cpp draws them)
bool  Motion_BodySteered();                           // the full body on and walking with the stick: the pawn turned for
                                                      // its legs by the way you walk (DesiredRotation), not your gun...
float Motion_BodySteerYaw();                          // ...that way (world yaw, radians): its legs face it
void  Motion_BodyCalStart();
void  Motion_BodyCalStop();
int   Motion_BodyCalStatus(char lines[4][160]);       // what to show: lines, and the phase (1 waiting, 2 holding, 3 done)
float VR_HeadRelZ();                                  // your head's height relative to where you recentred (metres)
float Motion_CameraLift(const FVector& gameCam);      // crouching for real: units to add back to the game's camera height
float Motion_StandEyeHeight();                       // the game's standing eye height above the floor (learnt; 0 = not yet)
float Hands_UnitMetres();
// The gun's ammo counter (the game shows it on the first-person gun, which VR doesn't draw)
struct GunDisp {
    int   kind;                        // 0 DC-17m blaster, 1 DC-17m sniper, 2 DC-17m anti-armour, 3 DC-15s, 4 any other gun
    float o[3], F[3], R[3], U[3], k;   // gun model origin, gun axes, world units per model unit
    float c[3], gx[3], gy[3], cell;    // kind 4: panel centre, digit right / up, digit height (world units)
    float off[4];                      // texture U offsets: hundreds, tens, ones, charge bar
    bool  show[4];
};
int  Motion_GunDisplays(GunDisp d[2]);                // the gun in your hand (+ the left pistol when dual wielding)
// A gun's own ammo display (counter_data.h), ready to draw: triangles in the world (n corners), their texture
// coordinates with the game's panner offsets applied, and the texture (texName in hudarmstextures.utx; null: the
// DC-17m's digit texture, read by art.cpp)
struct CtrDraw { const char* texName; int n; float p[48][3]; float uv[48][2]; };
int  Motion_GunCounters(CtrDraw* out, int max);      // the gun in your hand (+ the left pistol when dual wielding)
bool Hands_CounterTexFailed(const char* texName);    // hands.cpp: that game texture couldn't be read (RCVR's panel instead)
int  Motion_MuzzleFlashes(float pos[2][3], float age[2]);   // dual pistols: muzzle points and seconds since each fired
bool Motion_LeftGunPose(FVector& loc, FRotator& rot);     // dual pistols: where to draw the second one                             // metres per unit of the game's hand model (hand scale 1)
// Physical reload: power cells to draw (in the free hand, going into the well, falling, on the floor)
struct MagDraw { int kind; float o[3], F[3], R[3], U[3], k; float fill; };   // kind 0 DC-17m blaster, 1 sniper; o = the cell's
                                                                               // Clip-bone point, axes = the gun's when seated
int  Motion_MagDraws(MagDraw* out, int max);
// Scavenger droids: with the game's first-person view of a droid on your visor (the AttachedScavDroid "weapon") as the
// overlay: 3 = draw that view itself, put at loc/rot with DrawScale `scale` (locked to your headset, its drill at your
// visor); 1 = draw the droid itself instead (droid null = draw nothing but the hands). 2: some other overlay (your gun
// on its way down as the droid lands) - drawn as usual, the droid too, with its fov. 0: neither.
int  Motion_ScavOverlay(void* overlayActor, const char* cls, void** droid, FVector& loc, FRotator& rot, float& fov, float& scale);
float UE2_NearClip();                            // the engine's near clipping plane (world units from the eye)
bool Motion_ScavWantsEye();                      // drawing the droid on your face: read its eye bone now?
void Motion_ScavEyeSeen(float x, float y, float z);   // ...where it is, model units from its middle (as drawn)
bool UE2_BoolProp(const char* cls, const char* name, int& off, uint32_t& mask);   // a bool property: its dword and bit
// Holsters: the guns on your body that aren't in your hand (drawn with the held weapon's actor, mesh swapped)
// filter: 0 the whole model, 1 without its power cell, 2 only the sniper module, 3 only the anti-armour module,
// 4 without the heavy repeater's magazine, 5 only the blaster barrel, 6 the bare DC-17 core (no barrel), 7 ...nor its cell
struct HolsterDraw { void* sm; void* skinsFrom; FVector loc; FRotator rot; float scale; int filter; };
int  Motion_HolsterDraws(HolsterDraw* out, int max);
// Physical attachments: while a module is being pulled off the gun (or is off it, the game not yet switched),
// the gun in your hand is drawn with the blaster's model - this model and skins instead of its own (and, with the
// blaster barrel an attachment too, without the barrel: Motion_HideGunMag gives the filter).
bool Motion_HeldGunMesh(void** sm, void** skinsFrom);
bool RCVR_BarrelCutOK();                             // main.cpp: the blaster barrel can be drawn apart from the core
bool RCVR_ModdedAssetCompat();                       // main.cpp: g_cfg.moddedAssetCompat
bool RCVR_BlHandleCutOK();                           // main.cpp: the DC-17m blaster charging handle can be drawn apart
bool RCVR_SmgCutOK();                                // main.cpp: the Trandoshan SMG's clip and latch can be drawn apart
bool RCVR_SgCutOK();                                 // main.cpp: the Trandoshan shotgun's slide and barrel assembly can be drawn apart
bool RCVR_CcCutOK();                                 // main.cpp: the concussion rifle's cell, grip and body can be drawn apart
bool RCVR_BcCutOK();                                 // main.cpp: the bowcaster's magazine bar can be drawn apart from it
bool RCVR_RlCutOK();                                 // main.cpp: the rocket launcher's drum (its frame, its rockets) can be drawn apart
bool Motion_EffectFilter(void* owner, void* effectClass);   // motion.cpp: an animation's effect to let go (the shotgun's own spent case)
void* UE2_FindStaticMesh(const char* name, const char* path);
// audio.cpp: parts of the game's own sounds through Windows' wave-out mixer
int  Audio_Load(const char* objName);                // one of the game's sounds (gen_sound.uax), read on a thread: id, or -1
bool Audio_Ready(int id);                            // loaded (and the sound device working): play its parts
bool Audio_PlayPart(int id, float t0, float t1, float vol);   // [t0, t1) seconds of it, at vol x the game's sound volume
                                                     // (false: it couldn't - play the game's own sound instead)
void* UE2_DefaultObject(void* cls);
const char* UE2_ObjName(void* obj);
int   UE2_DrawScaleOffset();
int  Motion_HideGunMag();                             // the gun's own cell/magazine must not be drawn now (yours is out): filter mode
void RCVR_SetHideMag(bool on);                        // main.cpp: drop the gun model's cell from the next draws
void RCVR_SetMeshFilter(int mode);                    // ...or draw only part of it (HolsterDraw.filter values)
struct DrawSeen { unsigned n, numV; void* tex; bool left; };
void RCVR_WatchDraws(int mode, int tris, void* tex);   // main.cpp: note the next draws; leave out 1 all, 2 those of `tris`
                                                       // triangles, 3 those using texture `tex` (0: leave all in); 4 all,
                                                       // noting their lights - modes 2 and 3 then draw with those lights
int  RCVR_WatchDrawsEnd(DrawSeen* seen, int maxSeen, int* left);   // stop: the draws seen, how many were left out
int  RCVR_GunLightsCopied();                          // 1 the first-person gun got the third-person model's lights, 0 couldn't, -1 not yet
float UE2_HeldGunTop();                               // ue2.cpp: top of the animated first-person gun in your hand (-1: none)
void RCVR_ClearMagFilter();
void* UE2_FindSound(const char* path);
void  UE2_CaptureSpawnsBegin();                       // ProcessEvent hook: note the next projectile spawned...
void* UE2_CaptureSpawnsEnd();                         // ...(its BeginPlay events) until this; returns it (or null)
bool UE2_PlaySound(void* actor, const char* path, bool attenuate);
bool UE2_TraceDown(void* actor, const FVector& start, float depth, float& floorZ);
int  UE2_DefaultInt(void* obj, int offInt, int offCheckPtr);
void UE2_ForgetSoundMisses();
// menu.cpp
bool  Menu_IsOpen();
void  Menu_Toggle();
// ---------------------------------------------------------------- the laser pointer for menus (laser.cpp)
// A beam from a controller to the RCVR menu or the game's own menus (on the virtual screen): point, and the trigger clicks.
struct LaserHand {
    bool ok;                           // tracked this frame
    int  hand;                         // 0 the free hand, 1 the gun hand (g_hand's)
    unsigned dev;                      // its SteamVR device index
    float local[3][4];                 // the pointer on the controller (its 'tip', or the gun's aim): controller space
    float world[3][4];                 // ...in tracking space (seated): the beam leaves its origin along its -Z
    bool down, pressed, released;      // its trigger
};
enum { LASER_OFF = 0, LASER_MENU = 1, LASER_SCREEN = 2 };
int   Laser_Frame(int target, const LaserHand hands[2], int dominant);   // once a frame: bit i set = hand i's trigger
                                                                         // press went to the laser (it points at the menu)
bool  Laser_Working();                 // its overlays are up (else the triggers work the menus as before)
int   Menu_Laser(bool on, float x, float y, bool pressed, bool down);    // menu.cpp: x, y in the menu picture's pixels;
                                                                         // returns 1 onto another row, 2 a click
void  Motion_MenuClick(bool down);     // motion.cpp: the game's left mouse button (its menus)
unsigned Motion_MenuKeysSent();        // motion.cpp: how many times the stick has moved through the game's menus (a count)
// The laser as the game's mouse (ue2.cpp): on the menu with the focus, each frame the laser has it - MouseX / MouseY at
// x, y written just before. Returns MM_* bits, for the log. UE2_MenuMouseRelease puts back what it changed.
enum { MM_MENU = 1, MM_HOVER = 2, MM_SHOWN = 4, MM_SOURCE = 8, MM_NOARROW = 16, MM_BUSY = 32 };
int   UE2_MenuMouseOwn(float x, float y);
void  UE2_MenuMouseRelease();
bool  UE2_MenuNoRepeat();                       // (v159) the focused menu's repeat of a held button taken away (laser held down)
float UE2_VisorHudFov();                        // (v160) degrees the HUD on the game's 3D visor spans in this view (Visor size), 0 = not on it
void  Motion_LaserTick(int hand, unsigned short us);   // ...a tick in that hand
HWND  RCVR_GameWindow();               // main.cpp: the window the game draws into
void  Menu_ToggleWeapons();
// Where each frame's time went on the game's thread (the hitch log, vr.cpp): the hooks around the engine's parts add
// their time to this frame's part; VR_FrameMark, at the start of the game's drawing, closes the frame before.
enum { FT_PUMP, FT_DRAW, FT_VR, FT_PRESENT, FT_SYNC, FT_COPY, FT_WAIT, FT_OVERLAY, FT_SUBMIT, FT_PACE, FT_TICK,
       FT_PADS, FT_HAPTIC,                       // (inside the controller input / motion code: SteamVR's controller reads, vibration)
       FT_N };
void   Motion_InputStats();                      // motion.cpp: the keys' own thread - logged when a key was slow to go out
void   VR_FrameTime(int part, double ms);
void   VR_FrameMark();
double VR_NowMs();                               // a millisecond clock (QueryPerformanceCounter)
void  VR_FrameSync();                            // start of the game's drawing: multi-threaded output hands back the new pose                     // the weapon spawner page (- key)
// weapon spawner (motion.cpp): requests are carried out on the next game tick
int   Motion_SpawnCount();                       // entries: guns, then grenades, then "refill all ammo"
void  Motion_SpawnRequest(int n);
bool  Motion_SpawnStatus(char (*out)[32], int n);   // per entry: "in hand", "carried", "x 4"...; false = no player
void  Menu_Nav(int dy, int dx, bool select, bool back, int repeat);
void  Menu_Update();
float Motion_WeaponScale(float gameDS);
void  Motion_NoteGamePose(const FRotator& r);
// hands.cpp
void  Hands_Draw(IDirect3DDevice9* dev, int eye, bool inScene);
void  Hands_ResetEye(int eye);

// ---------------------------------------------------------------- true sniper scope
// motion.cpp decides when your eye is at the DC-17m's scope and where the scope is; vr.cpp has the engine draw the
// frame once more from the scope (narrow field of view) before the eyes; scope.cpp dresses that image in the game's
// sniper overlay and reticle and draws it on the eyepiece as an image at infinity (like a real scope).
// The scope image covers s in [-kScopeSMax, kScopeSMax] on both axes, s = 1 being the edge of the clear circle.
static const float kScopeSMax = 1.75f;
struct ScopeLens { float C[3], N[3], R[3], U[3]; float radius; float alpha; };   // eyepiece centre, tube axes
                                                                                 // (N toward the target), world units
struct ScopeHud  { float recharge; int zoom, nZoom; };
bool  Motion_ScopeWanted(float& tanR);                // draw the scope's view this frame (tan of its half-size)
bool  Motion_ScopeCamera(FVector& loc, FRotator& rot, float F[3], float R[3], float U[3]);   // its camera (world)
bool  Motion_ScopeLens(ScopeLens& L);
void  Motion_ScopeHud(ScopeHud& h);
float Motion_ScopeFieldTan();                         // tan of half the clear circle's apparent size (s = 1)
bool  VR_ScopePass();                                 // the engine is drawing the scope's view right now
float VR_ScopeBegin(float tanR);                      // -> the FOVAngle to draw it with (0 = not now)
void  VR_ScopeEnd(bool drawn);
uint64_t VR_FrameIndex();
bool  Scope_Compose(IDirect3DDevice9* dev, IDirect3DSurface9* src, const RECT& crop, const float F[3], const float R[3], const float U[3]);
bool  Scope_HaveImage();                              // a fresh scope image is ready for the lens
// ---------------------------------------------------------------- night vision (nightvision.cpp)
void  NightVision_NoteHelmet(void* helmet);           // the helmet is about to draw: which vision mode the game is in
void  NightVision_EyeBegin();                         // an eye's (or the scope's) picture starts
void  NightVision_WorkingTarget(bool offscreen);      // UFrameFX::SetWorkingTarget just ran: really drawing off-screen?
void  NightVision_FrameFxWorld();                     // the game's frame effects are putting the world back now
bool  NightVision_SkipFrameFx();                      // leave out the game's own frame-effect passes now
void  NightVision_BeforeHelmet(IDirect3DDevice9* dev);   // draw it into the picture before the helmet and its HUD
void  NightVision_AtCapture(IDirect3DDevice9* dev);   // ...or at the end of the eye, if the helmet didn't come
void  NightVision_OnDeviceReset();
void  NightVision_NoteOverlay();                       // an overlay actor drawn (your gun, the body): for the log
bool  NightVision_Wanted();                           // the game's in its low-light mode (and RCVR's night vision is on)
bool  NightVision_FrameFxWork();                      // the game's frame effects draw its view off-screen (seen lately)
void  VR_HudEyeMap(float c[4], bool atDistance = false);                       // vr.cpp: the helmet HUD's canvas in this eye (NDC: c0 x + c2, c1 y + c3)
void  Scope_DrawLens(IDirect3DDevice9* dev, const float eye[3]);   // inside Hands_Draw: world, view, projection set
void  Scope_OnDeviceReset();

