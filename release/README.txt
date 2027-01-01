RCVR - VR for Star Wars: Republic Commando
Early access, build @VERSION@
==============================================================================

!! WARNING: MADE BY AI, NOT REVIEWED BY HUMANS !!
RCVR (its code, this guide and the manual) was written by Claude, an AI
model made by Anthropic, for Haloexe. No human has reviewed the code: it has
only been tried out by playing the game. Expect bugs, and use it at your own
risk. As its licence says, it comes with no warranty.

RCVR puts Republic Commando in VR: head tracking in stereo 3D, both hands
tracked, your gun in your hand and aimed where it points, and the commando's
gear made physical - holsters on your body, reloading by hand, the DC-17m's
attachments, grenades you throw, a sniper scope you look through.

It's one drop-in file, d3d8.dll. No game files are changed, and RCVR carries
none of the game's art: the models and textures it draws with (the
commando's gloves, his hands on each gun, ammo counters, power cells and
magazines, the scope's overlay) are read from your own copy of the game
when it starts.

This is an early build: expect rough edges. If something goes wrong, the log
file says what happened (see SOMETHING WRONG? below).


REQUIREMENTS
------------
- Star Wars: Republic Commando for PC (Steam or GOG).
- A PC VR headset with motion controllers, running through SteamVR: a Quest
  over Link, Air Link, Steam Link or Virtual Desktop, an Index, a Vive...
  RCVR was made and tested with a Quest 3 and its Touch controllers.
- SteamVR.
- The Microsoft DirectX End-User Runtime (d3dx9_43.dll). Most PCs that play
  games already have it.


INSTALL
-------
1. Find your Republic Commando folder: the one with
   GameData\System\SWRepublicCommando.exe in it. On Steam that's usually
     C:\Program Files (x86)\Steam\steamapps\common\Star Wars Republic Commando

2. Copy the GameData folder from this zip into it. That puts three files into
   GameData\System: d3d8.dll, openvr_api.dll and rcvr.ini.
   (Windows asks for permission to copy into Program Files: click Continue.)

3. Start SteamVR, then the game: from Steam, or with "Play RC in VR.bat" from
   this zip (put it in the Republic Commando folder, next to GameData).
   There's nothing to change in Steam. If SteamVR shows the game on its flat
   theater screen, the screen goes away by itself once RCVR starts VR.
   (Older guides say to untick "Use Desktop Game Theatre" in the game's Steam
   properties: that setting is gone from Steam, and isn't needed.)

If a box says d3dx9_43.dll is missing, install the DirectX End-User Runtime
from Microsoft's website.

Updating to a newer RCVR: copy just the new d3d8.dll over the old one. Keep
your rcvr.ini: it holds your settings. Don't copy someone else's rcvr.ini
over yours: settings that suit their PC and headset can break the picture
on yours.

Uninstalling: delete d3d8.dll, openvr_api.dll and rcvr.ini from
GameData\System.


FIRST TIME IN
-------------
- Menus, loading screens and films show on a big flat screen in front of you.
  Point a controller at it and pull the trigger to click.
- In the game's video options, pick a high resolution. RCVR widens
  the game's field of view by itself to fill your headset.
- Looks blurry? Raise "Headset resolution" in the RCVR menu (VIEW). It makes
  the game draw each eye bigger than its window: 200% is twice as wide and
  twice as tall. It goes up to 500% and multiplies the resolution picked in
  the game's options. Higher works the graphics card harder.
- Face forward and press F6 to recenter (or "Recenter view" in the RCVR
  menu). Recenter standing up if you play standing.
- Hold the right thumbstick in for about a second to open the RCVR menu (or
  press numpad +). Hold it in again, or press B, to close it.
  Everything RCVR does can be switched on or off and tuned there. Changes
  save at once.
- A Quest on Link runs at 72 Hz unless you change it. 90 Hz or more feels
  much smoother: set it in the app that streams to your headset (the Meta
  Horizon Link app, Steam Link or Virtual Desktop).


CONTROLS
--------
For right-handed play. "Left-handed" in the RCVR menu swaps the hands.

  Right trigger ........ fire
  Right grip ........... hold your gun (squeeze at a holster to take a gun,
                         let go to put it back)
  A .................... jump
  B .................... reload (eject the gun's cell or magazine)
  Right stick .......... turn (snap turns; smooth turning in the RCVR menu)
  Right stick up/down .. next / previous weapon, the DC-17m's sniper mode too.
                         Off to start: "Stick switches weapons" in the RCVR
                         menu (WEAPONS)
  Right stick click .... headlamp / night vision
  Left stick ........... move
  Left stick click ..... crouch
  Left stick held in
   + flick right stick . squad orders (the game's F1 to F4):
                         up    Search & Destroy (F1)
                         left  Form Up (F2)
                         right Secure Position (F3)
                         down  Recall (F4)
                         For an order on a marked spot (a door, a sniper
                         post), point at it and press X.
  Left trigger ......... throw a grenade (arms one you hold in that hand)
  Left grip ............ brace the gun with both hands; take a cell, a
                         grenade or an attachment from your chest
  X .................... use / interact (get on and off turrets; pick up a
                         gun: point your gun hand at it, the crosshair turns
                         cyan)
  Y .................... pause menu (with hand signals on: Y + B; below)
  Hold right stick in .. RCVR menu (about a second; again to close it)
  Punch or slash with your free hand: the wrist knife.
  Swing the gun hard:   a gun bash.

  SQUAD ORDERS. Hold the left stick in and flick the right stick: up / left /
  right / down = Search & Destroy / Form Up / Secure Position / Recall (F1-F4).
  X on a squad marker sends a squadmate there (or calls him off it).
  Your gun stays in your hand ("Orders keep your gun", OrderKeepsGun).

  HAND SIGNALS (off to start: "Squad orders by hand signal" in the RCVR menu,
  HandSignals=1). Then Y + B is the pause menu, and:
  hold Y, sign with that (free) hand, let go of Y:
    two pushes forward, palm first ...... Search & Destroy (F1)
    hand up by your face, then down ..... Form Up (F2)
    a level circle (a lasso) ............ Recall (F4)
  Tap Y twice: Secure Position (F3), where your gun points.
  A short buzz = order given, two short buzzes = sign not recognised.
  The sticks still work too. Not recognised? "Hand signal settings..." in the
  RCVR menu (HANDS), or Sign* in rcvr.ini; each sign is in rcvr.log ("Hand signal").

  The buttons press the game's own keys. If you changed a key in the game's
  Controls menu (put zoom on the right mouse button, say), the button follows
  your binding: the left trigger still throws a grenade.

  The controllers vibrate as you fire, jump and land, when your shots hit
  an enemy (twice for a kill) and when something explodes near you.
  Footsteps can vibrate too. Each has its own switch in the RCVR menu.

  Keyboard: F6 recenter, F10 virtual screen (auto / always / never),
  F11 stereo mode, Scroll Lock head tracking on/off, numpad + RCVR menu,
  - (main keyboard) weapon spawner, F12 move the gun in your hand.


MENUS
-----
Point a controller at a menu - the game's own, or the RCVR menu - and a laser
shows where you're pointing. Pull that controller's trigger to click. Pull the
other controller's trigger to move the laser to that hand. On the game's menus
the laser is the mouse: once you move the dot, the game's arrow follows it and
the button under it lights up.

In the RCVR menu, point at a setting to see what it does, and click its < or >
to change it (hold the trigger to keep going).

CROSSHAIR is at the top of the RCVR menu: turn the crosshair on or off and
change its size. With it off there's no crosshair at all. "Hide the game's
crosshair" keeps the game's own (in the middle of your view, where your head
points) away either way.

The sticks still move through menus, A selects and B goes back. After the
stick has moved through a menu, move the dot again to bring the arrow back. To
turn the laser off, use "Laser pointer in menus" in the RCVR menu.

If another program's window is in front of the game's on your PC (it often is
as the game starts), your first click brings the game's window to the front
and then goes through. A button brings it forward too: press it again.


YOUR GEAR
---------
Holsters    Your pistol is on your gun-hand hip, the DC-17m over your
            gun-hand shoulder, and a gun you picked up over the other
            shoulder. Reach there and squeeze the gun hand's grip to draw;
            let go to holster it.

Picking a   Point your gun hand at a gun on the floor and press X. It comes
gun up      into your gun hand, in place of the gun there. An empty hand gets
            it too: it stays in your open hand until you squeeze the grip.
            Let go of it and it goes over your other shoulder. You carry one
            such gun at a time: another one takes its place, and the old one
            drops at your feet. To take it from your back, reach across with
            your gun hand, or over that shoulder with your other hand, and
            squeeze.

Two hands   Squeeze your other hand's grip under the front of the gun to aim
            with both hands.

Reloading   B ejects the cell or magazine. Squeeze your free hand's grip at
            your chest for a new one, and push it into the gun - on the
            DC-17m, into the well on its left side. Every gun has its own
            way: the shotgun takes shells in its side and pumps, the
            concussion rifle breaks open, the bowcaster takes a bar on top,
            the rocket launcher a drum. Manual.md has each one.

DC-17m      The sniper and anti-armour modules hang on your chest, and the
attachments blaster barrel is one too. To switch modes: take the barrel off
            (grab it on top and pull your hand away), then hold a module along
            the gun in front of where it goes and push it back until it locks.
            To take a module off, squeeze on it - or brace the gun's front and
            pull that hand forward off the muzzle.
            Easier: turn on "Stick switches weapons" (RCVR menu, WEAPONS)
            and flick the right stick up or down.

Grenades    They hang on your chest on the gun-hand side. Take one with an
            empty hand, pull that hand's trigger to arm it, and throw it.
            Too short? Raise "Grenade throw strength" in the RCVR menu.

Sniper      With the sniper module on, raise the scope to your eye. Right
scope       stick up and down zooms.

Melee       Punch or slash with your free hand and the wrist knife comes out.

Turrets     Walk up and press X. Squeeze a grip on the gun to take hold of it:
            it follows your hands at its own speed. Either trigger fires; X
            gets off again.

Weapon      Press - on the keyboard (or WEAPONS in the RCVR menu) for any gun,
spawner     grenades, full ammo or a turret, anywhere.

Full body   Experimental, so off to start: "Full body (experimental)" in the
            RCVR menu. Crouching for real works without it. "Calibrate body
            (T-pose)" there lets you see from your own height.


SOMETHING WRONG?
----------------
Everything RCVR does goes into GameData\System\rcvr.log. Its first line names
the build. Please include that file with any report. It records where the
game is installed and your headset's IPD; the game's own log
(SWRepublicCommando.log) also has your Windows user name and your PC's
name in it - look a log over before posting it publicly.

- The game stays on a flat screen floating in VR, or there's no VR at all:
  RCVR didn't start VR. Start SteamVR first, then the game. The log says
  "VR_Init failed" when RCVR couldn't find SteamVR.
- Plain grey gloves, no magazine in your hand or no attachments on your
  chest, with a texture pack or the SWRC Remaster installed: update to v165.
  If something is still missing, send the log (its "Game art:" lines).
- It's blurry: raise "Headset resolution" in the RCVR menu (VIEW). The size
  beside it says "now" once it's in use. The log's "Each eye sees about" line
  says how many pixels each eye gets, against SteamVR's size for your
  headset; going past that makes little difference. (Before v149, with the
  game's Bloom or other frame effects on, it sharpened the HUD but not the
  world.)
- The frame rate sticks at 60, or your monitor's refresh rate: update to v168
  (fullscreen, the monitor held the headset back). If it stays, look for VSync or a frame rate limit in your
  graphics card's control panel.
- It stutters: raise the headset's refresh rate (FIRST TIME IN). The log's
  "Perf:" lines every 5 seconds show the frame rate and what took the time.
- The world feels too big or too small: RCVR menu > VIEW > "Restore
  recommended view settings".
- Your hands don't line up with the guns: keep "Head & hand scale" (VIEW;
  "Eye alignment" before v142) at 95. "Restore recommended view settings"
  puts it back. Lowering it doesn't fix a doubled HUD. Since v143 your
  shots and crosshair stay on the gun's barrel at any setting.
- The game's Helmet option works in VR (since v147): on, the HUD is on the
  helmet's 3D visor; off, the plain HUD. "Visor size" and "HUD height"
  (VIEW) size and raise the visor (84 is its own size). If the visor looks
  doubled, turn off "Game's helmet visor" in the RCVR menu (VIEW): the HUD
  is then drawn flat in the middle of your view, whatever the option.
- The visor looks small, its rim floating round the middle of your view:
  since v160 it has its own size, "Visor size" (VIEW, 100 to start).
  Before v160 "HUD size" sized it, and that starts at 55, which drew the
  visor at about half its size. "HUD size" now sizes only the flat HUD.
- A gun sits wrong in your hand: press F12 (or "Calibrate held gun" in the
  RCVR menu, WEAPONS), move and turn it with the sticks, then hold the right
  stick in for a second (or press F12 again) to save it for that gun and get
  your buttons back. "Reset held gun to defaults" undoes it. Before v164 only
  F12 on the keyboard ended it. Since v150 your aim turns with it: the gun shoots
  where its barrel points ("Aim follows the gun's angle" in the same part of
  the menu).
- A bolt's streak shows behind your gun as you fire: raise "Bolts out of
  the barrel" (RCVR menu, WEAPONS). Since v152 each of your bolts stays
  hidden until it's as far out of the muzzle as its streak reaches back, so
  it starts at the barrel; lower it if bolts appear too far out.
- No muzzle flash on the second pistol when dual wielding: since v154 each
  left shot makes the pistol's own flash at the left muzzle. If there's
  still none, send the log (the "Muzzle flash:" lines).
- Shots seem to come from beside you as you strafe: since v157 your shots
  fly straight down the barrel from the first ("Shots straight down the
  barrel"), your bolts leave at their full speed ("Bolts at full speed"),
  and as you move each one is drawn leaving the gun you hold ("Bolts drawn
  from your gun"), all under WEAPONS.
- Gun too big or small: "Gun size (every gun)" (WEAPONS) sizes them all,
  "Held gun size" just the one in your hand.
- Your other hand won't take hold of the gun, or lets go: "Two-handed
  reach" (WEAPONS) makes the zone bigger; "Two-handed: keep hold" keeps
  hold until you let go of the grip.
- The HUD on the helmet's visor is cut off at the top, bottom or sides:
  lower "Visor readouts' size" (VIEW, v169).
- HUD readouts too far out to the sides: "HUD width" (VIEW) brings them in.
- Night vision's depth looks off, or your gun and body show twice in it:
  update to v157. With the game's Bloom or Blur on, the game showed each
  eye the other eye's (blurred) picture; each eye now gets its own, sharp
  ("Game's vision blur" off, VIEW).
- The picture is zoomed, displaced or doubled as soon as a level loads:
  "Exact per-eye view" (VIEW) was on with the game's Bloom or Blur on.
  Since v157 it's set aside by itself while they're on. Before that:
  RCVR menu > VIEW > "Restore recommended view settings".
- Clicks and buttons do nothing at the start until you bring the game
  forward on the desktop: update to v158 (your first click or button now
  brings it to the front). If it still stays behind, the log's "Window:"
  line says why; Alt+Tab to the game, or click it on the desktop.
- Opening the weapon spawner (the - key) also shrinks the HUD: update to
  v158. It sets the game's own ShrinkHUD on that key aside while it runs.
- A menu button acts several times (the game saved again and again): update
  to v159. Each pull of the trigger now presses a button once, however long
  you hold it.
- A gun you pick up "drops back to the floor", or nothing seems to happen:
  update to v163 (it comes into your gun hand, empty or not). Before v161
  it went onto your back without a sign, over your other shoulder, and the
  next one you picked up took its place: the old one dropped at your feet.
- You look down and see a gun at your belt that you can't take: that's the
  DC-17m's sniper attachment. Take it with your free hand while the DC-17m
  is in your gun hand. A gun you picked up is on your back, over your other
  shoulder.
- Squeezing at your shoulder doesn't take the gun on your back: since v161
  either hand takes it, and it works while you look at that shoulder. Your
  gun hand has to be empty first (let go of its grip), or use the other
  hand. A double buzz means that gun has no shots left.
- The game's arrow doesn't follow the laser: move the dot a little (after
  the stick, the laser takes the mouse back once the dot moves). If it still
  doesn't, use the sticks and A, and send the log.
- Plain grey gloves instead of the commando's, and the log says "Game art:
  ... missing": RCVR couldn't read those from the game's files. On Steam,
  Verify integrity of game files, and send the log.

Manual.md (in this zip) describes every feature and setting in detail, with a
longer list of what the log's messages mean.


KNOWN LIMITS OF THIS EARLY BUILD
--------------------------------
- Made and tested for the single-player campaign.
- The full body is experimental: it doesn't always keep up when you move
  around a lot.
- Tested on one PC with a Quest 3. Other headsets and controllers should
  work through SteamVR, but haven't been tried yet.


CREDITS AND LICENCES
--------------------
RCVR was written by Claude, an AI model made by Anthropic, for Haloexe,
who tested it in VR. No human has reviewed its code.

RCVR is a free fan-made mod. It is not made, endorsed or supported by
Lucasfilm, Disney, LucasArts or Aspyr. You need your own copy of Star Wars:
Republic Commando. RCVR's own code is under the MIT licence
(LICENSES\RCVR-LICENSE.txt); its source is at https://github.com/Haloexe/RCVR

RCVR includes:
- d3d8to9, Copyright (C) 2015 Patrick Mours - BSD 2-clause licence
- MinHook, Copyright (C) 2009-2017 Tsuda Kageyu (with HDE, Copyright (c)
  2008-2009 Vyacheslav Patkov) - BSD 2-clause licence
- OpenVR SDK, Copyright (c) 2015 Valve Corporation - BSD 3-clause licence
- code based on UE Viewer (reading the game's model formats), Copyright
  2022 Konstantin Nosov - MIT licence
- code based on Pillow (its Lanczos image filter), Copyright 1997-2011
  Secret Labs AB, 1995-2011 Fredrik Lundh, 2010 Jeffrey A. Clark and
  contributors - MIT-CMU licence
Their licence texts are in the LICENSES folder.
