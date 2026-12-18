// RCVR - the game's key bindings. RCVR presses the game's keys for the controller's buttons: its default keys out of the
// box (rcvr.ini Key*, and Shift, F1-F4 and the mouse wheel). A player who has given an action another key in the game's
// Controls menu got something else from that button - the left trigger zoomed for a player whose right mouse button
// zooms. So each key RCVR presses is checked against the game's bindings as it has them now (its input object, read in
// ue2.cpp) and its own defaults (System\User.ini - the game keeps a player's changes in their profile's User.ini, under
// Save): when RCVR's key no longer runs the command the defaults give it, RCVR presses whichever key runs that command
// now - or nothing, when no key or mouse button it can press does. A key set to something else in rcvr.ini is left alone.
#include "common.h"
#include <stdio.h>
#include <string.h>
#include <ctype.h>

bool UE2_KeyBinding(int ik, char* out, int outLen);       // ue2.cpp: the game's command on that key now
bool UE2_ClearKeyBinding(int ik);                           // ue2.cpp (v158): that key's command emptied in the running game
const char* RCVR_Dir();                                     // main.cpp: the game's System folder

int g_keyWalk = 0x10, g_keyOrder[4] = { 0x70, 0x71, 0x72, 0x73 }, g_keyNextWeapon = 0xEC, g_keyPrevWeapon = 0xED;

struct BindAct {
    const char* what;        // the action (the log)
    const char* button;      // the controller's button for it (the log)
    int*        key;         // the key RCVR presses for it
    int         def;         // RCVR's default key
    int         ini;         // the key rcvr.ini gave it (-1: not read yet)
    char        cmd[192];    // the game's default command on `def`
};
static BindAct g_acts[] = {
    { "fire",                   "right trigger",            &g_cfg.keyFire,     0x01, -1, "" },
    { "melee",                  "right grip",               &g_cfg.keyAltFire,  'E',  -1, "" },
    { "jump",                   "A",                        &g_cfg.keyJump,     0x20, -1, "" },
    { "reload",                 "B",                        &g_cfg.keyReload,   'R',  -1, "" },
    { "throw a grenade",        "left trigger",             &g_cfg.keyGrenade,  0x02, -1, "" },
    { "use",                    "X",                        &g_cfg.keyUse,      'F',  -1, "" },
    { "pause menu",             "Y (hand signals on: Y + B)", &g_cfg.keyMenu,     0x1B, -1, "" },
    { "headlamp",               "right stick click",        &g_cfg.keyHeadlamp, 'X',  -1, "" },
    { "crouch",                 "left stick click",         &g_cfg.keyCrouch,   'C',  -1, "" },
    { "walk",                   "left stick pushed gently", &g_keyWalk,        0x10, -1, "" },
    { "order Search & Destroy", "left stick in + right up / sign: two pushes",  &g_keyOrder[0],    0x70, -1, "" },
    { "order Form Up",          "left stick in + right left / sign: hand down", &g_keyOrder[1],   0x71, -1, "" },
    { "order Secure Position",  "left stick in + right right / sign: Y twice", &g_keyOrder[2],  0x72, -1, "" },
    { "order Recall",           "left stick in + right down / sign: a lasso", &g_keyOrder[3],   0x73, -1, "" },
    { "next weapon",            "right stick up",           &g_keyNextWeapon,   0xEC, -1, "" },
    { "previous weapon",        "right stick down",         &g_keyPrevWeapon,   0xED, -1, "" },
};
static const int kActs = (int)(sizeof(g_acts) / sizeof(g_acts[0]));

// The game's name for a key (its User.ini's [Engine.Input] names: Unreal key codes, the keyboard's = Windows' own).
static const char* KeyName(int ik, char* buf, size_t n)
{
    static const struct { unsigned char ik; const char* n; } t[] = {
        { 0x01, "LeftMouse" }, { 0x02, "RightMouse" }, { 0x04, "MiddleMouse" }, { 0x08, "Backspace" }, { 0x09, "Tab" },
        { 0x0D, "Enter" }, { 0x10, "Shift" }, { 0x11, "Ctrl" }, { 0x12, "Alt" }, { 0x13, "Pause" }, { 0x14, "CapsLock" },
        { 0x1B, "Escape" }, { 0x20, "Space" }, { 0x21, "PageUp" }, { 0x22, "PageDown" }, { 0x23, "End" }, { 0x24, "Home" },
        { 0x25, "Left" }, { 0x26, "Up" }, { 0x27, "Right" }, { 0x28, "Down" }, { 0x2D, "Insert" }, { 0x2E, "Delete" },
        { 0x6A, "GreyStar" }, { 0x6B, "GreyPlus" }, { 0x6D, "GreyMinus" }, { 0x6E, "NumPadPeriod" }, { 0x6F, "GreySlash" },
        { 0x90, "NumLock" }, { 0x91, "ScrollLock" }, { 0xA0, "LShift" }, { 0xA1, "RShift" }, { 0xA2, "LControl" },
        { 0xA3, "RControl" }, { 0xBA, "Semicolon" }, { 0xBB, "Equals" }, { 0xBC, "Comma" }, { 0xBD, "Minus" },
        { 0xBE, "Period" }, { 0xBF, "Slash" }, { 0xC0, "Tilde" }, { 0xC1, "Mouse4" }, { 0xC2, "Mouse5" }, { 0xC3, "Mouse6" },
        { 0xC4, "Mouse7" }, { 0xC5, "Mouse8" }, { 0xDB, "LeftBracket" }, { 0xDC, "Backslash" }, { 0xDD, "RightBracket" },
        { 0xDE, "SingleQuote" }, { 0xEC, "MouseWheelUp" }, { 0xED, "MouseWheelDown" },
    };
    for (const auto& e : t) if (e.ik == ik) return e.n;
    if ((ik >= '0' && ik <= '9') || (ik >= 'A' && ik <= 'Z')) snprintf(buf, n, "%c", ik);
    else if (ik >= 0x60 && ik <= 0x69) snprintf(buf, n, "NumPad%d", ik - 0x60);
    else if (ik >= 0x70 && ik <= 0x87) snprintf(buf, n, "F%d", ik - 0x6F);
    else if (ik >= 0xC8 && ik <= 0xD7) snprintf(buf, n, "a gamepad button (0x%02X)", ik);
    else snprintf(buf, n, "key 0x%02X", ik);
    return buf;
}
// Keys RCVR can press as Windows input (motion.cpp SendRaw): the mouse's five buttons and its wheel, and a keyboard key
// that has a scan code. Not the game's gamepad buttons nor its mouse's axes.
static bool Pressable(int ik)
{
    if (ik == 0x01 || ik == 0x02 || ik == 0x04 || ik == 0xC1 || ik == 0xC2 || ik == 0xEC || ik == 0xED) return true;
    if (ik < 0x08 || ik > 0xDE || (ik >= 0xC1 && ik <= 0xDA) || ik == 0x13) return false;
    if (ik == 0x2C || (ik >= 0x5B && ik <= 0x5D)) return false;       // (Print Screen, the Windows and menu keys: never)
    return MapVirtualKeyA((UINT)ik, 0 /*MAPVK_VK_TO_VSC*/) != 0;
}
// Two commands the same, but for case, spaces and quotes.
static bool SameCmd(const char* a, const char* b)
{
    for (;;) {
        while (*a == ' ' || *a == '\t' || *a == '"') ++a;
        while (*b == ' ' || *b == '\t' || *b == '"') ++b;
        if (!*a || !*b) return !*a && !*b;
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return false;
        ++a; ++b;
    }
}
static void Short(const char* s, char* out, size_t n)      // (a command in the log: its first 60 characters)
{
    size_t k = 0;
    for (; s[k] && k + 1 < n && k < 60; ++k) out[k] = s[k];
    out[k] = 0;
    if (s[k] && k >= 60 && n > 64) strcat(out, "...");
}

// Once: rcvr.ini's keys as they were loaded, and the game's defaults (System\User.ini, else DefUser.ini).
static bool g_defRead = false, g_defOk = false;
static void ReadDefaults()
{
    g_defRead = true;
    for (auto& a : g_acts) a.ini = *a.key;
    static const char* const files[] = { "User.ini", "DefUser.ini" };
    for (const char* f : files) {
        char path[MAX_PATH];
        snprintf(path, sizeof(path), "%s%s", RCVR_Dir(), f);
        int got = 0;
        for (auto& a : g_acts) {
            char nb[32];
            GetPrivateProfileStringA("Engine.Input", KeyName(a.def, nb, sizeof(nb)), "", a.cmd, sizeof(a.cmd), path);
            if (a.cmd[0]) ++got;
        }
        if (got) { g_defOk = true; Log("Key bindings: the game's defaults read from %s (%d of RCVR's %d keys have a command there)", f, got, kActs); return; }
    }
    Log("Key bindings: the game's defaults (System\\User.ini [Engine.Input]) couldn't be read - RCVR presses its own keys "
        "(rcvr.ini Key*), whatever the game's controls have on them");
}

static bool Adopt(bool first)
{
    bool changed = false;
    static int logs = 0;
    for (auto& a : g_acts) {
        int want = a.def;
        char nb[32], nb2[40], cur[192] = "", s1[72], s2[72];
        if (a.ini != a.def) want = a.ini;                    // rcvr.ini names a key of its own for it: that one
        else if (a.cmd[0] && UE2_KeyBinding(a.def, cur, sizeof(cur)) && !SameCmd(cur, a.cmd)) {
            want = 0;                                        // its key does something else now: the key that does it
            for (int ik = 1; ik <= 0xFE && !want; ++ik) {
                char c2[192];
                if (ik != a.def && Pressable(ik) && UE2_KeyBinding(ik, c2, sizeof(c2)) && SameCmd(c2, a.cmd)) want = ik;
            }
        }
        if (want == *a.key) continue;
        Short(a.cmd, s1, sizeof(s1)); Short(cur, s2, sizeof(s2));
        char runs[80];
        if (cur[0]) snprintf(runs, sizeof(runs), "'%s'", s2); else snprintf(runs, sizeof(runs), "nothing");
        const char* defName = KeyName(a.def, nb, sizeof(nb));
        if (logs++ < 40) {
            if (want == a.def)
                Log("Key bindings: %s ('%s') is back on %s in your game's controls - the %s presses %s", a.what, s1, defName, a.button, defName);
            else if (want)
                Log("Key bindings: %s ('%s') is on %s in your game's controls, and %s runs %s - the %s presses %s instead",
                    a.what, s1, KeyName(want, nb2, sizeof(nb2)), defName, runs, a.button, KeyName(want, nb2, sizeof(nb2)));
            else
                Log("Key bindings: %s ('%s') isn't on any key or mouse button RCVR can press in your game's controls, and %s runs "
                    "%s - the %s does nothing until the game's Controls menu puts %s on a key again", a.what, s1, defName, runs,
                    a.button, a.what);
        }
        *a.key = want;
        changed = true;
    }
    if (first) {                                             // once: what RCVR's keys run in the game (the next log's answer)
        char line[1200]; int n = 0;
        n += snprintf(line + n, sizeof(line) - n, "Key bindings: the game's commands on the keys RCVR presses -");
        for (auto& a : g_acts) {
            if (!*a.key) continue;
            char nb[32], cur[192] = "", s[72], q[80];
            UE2_KeyBinding(*a.key, cur, sizeof(cur)); Short(cur, s, sizeof(s));
            if (s[0]) snprintf(q, sizeof(q), "'%s'", s); else snprintf(q, sizeof(q), "nothing");
            if (n < (int)sizeof(line) - 120) n += snprintf(line + n, sizeof(line) - n, " %s %s %s;", a.what, KeyName(*a.key, nb, sizeof(nb)), q);
        }
        Log("%s", line);
    }
    return changed;
}

// (v158) The weapon spawner on - (WeaponMenuKey, as it comes): out of the box the game has ShrinkHUD on that key, so
// opening the spawner shrank the HUD as well, for anyone whose User.ini still has it - installing RCVR leaves the game's
// files as they are. That one command is emptied in the running game, and again whenever the game reads its bindings
// anew (a profile loaded): checked every 2 s. Anything else on - is the player's own choice and stays, with a word in
// the log (WeaponMenuKey moves the spawner to another key).
static void SpawnerKeyFree()
{
    const int kMinus = 0xBD;
    if (g_cfg.weaponMenuKey != kMinus || g_cfg.menuKey == kMinus) return;
    char cur[192];
    if (!UE2_KeyBinding(kMinus, cur, sizeof(cur)) || !cur[0]) return;
    static int cleared = 0;
    static bool otherLogged = false;
    if (SameCmd(cur, "ShrinkHUD")) {
        if (UE2_ClearKeyBinding(kMinus) && cleared++ < 4) {
            if (cleared == 1)
                Log("Weapon spawner key: the game's own command on the - key (ShrinkHUD) set aside while RCVR runs, so - opens the "
                    "weapon spawner and nothing else (User.ini left as it is; WeaponMenuKey in rcvr.ini moves the spawner to "
                    "another key)");
            else Log("Weapon spawner key: the game put ShrinkHUD back on the - key (it read its bindings anew) - set aside again");
        }
    } else if (!otherLogged) {
        otherLogged = true;
        char s[72]; Short(cur, s, sizeof(s));
        Log("Weapon spawner key: your game's controls have '%s' on - too: it runs as well when - opens the spawner "
            "(WeaponMenuKey in rcvr.ini moves the spawner to another key)", s);
    }
}

bool Bindings_Update()
{
    static DWORD next = 0, since = 0;
    static unsigned lastHash = 0;
    static bool firstDone = false, failLogged = false;
    DWORD now = GetTickCount();
    if (next && (int)(now - next) < 0) return false;
    next = now + 2000;
    if (!since) since = now;
    if (!g_defRead) ReadDefaults();
    char b[192];
    if (!UE2_KeyBinding(0x01, b, sizeof(b))) {               // (the game's input object not there, or not readable)
        if (g_defOk && !failLogged && now - since > 60000) {
            failLogged = true;
            Log("Key bindings: the game's bindings couldn't be read - RCVR presses its own keys (rcvr.ini Key*)");
        }
        return false;
    }
    SpawnerKeyFree();                                        // (v158; before the look below, which then sees it emptied)
    if (!g_defOk) return false;
    unsigned h = 2166136261u;                                // every key's command: anything rebound changes it
    for (int ik = 1; ik <= 0xFE; ++ik) {
        if (!UE2_KeyBinding(ik, b, sizeof(b))) { h = (h ^ 0x7Fu) * 16777619u; continue; }   // (one that can't be read)
        for (const char* p = b; *p; ++p) h = (h ^ (unsigned char)tolower((unsigned char)*p)) * 16777619u;
        h = (h ^ 0x1Fu) * 16777619u;
    }
    if (firstDone && h == lastHash) return false;
    lastHash = h;
    bool first = !firstDone;
    firstDone = true;
    return Adopt(first);
}
