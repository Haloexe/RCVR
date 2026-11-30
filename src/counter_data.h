// RCVR - where each gun's own ammo display sits on the third-person model in your hand (motion.cpp), and which part of
// which texture it shows. These are RCVR's own placements: the guns' first-person models (hudarms.ukx) each have a
// display, but the third-person models (weapons.usx) RCVR holds have them painted on or not at all, so RCVR placed each
// display on its third-person model (where the first-person model has it, fitted to the third-person model's surface)
// and chose the part of the digits' texture it shows for the game's panners to slide. The digits themselves are the
// game's own textures (hudarmstextures.utx: gametex.cpp; the DC-17m's, art.cpp). The LS-150 heavy repeater's
// third-person model has a display of its own: that one is read from the model as the game starts (art.cpp:
// g_art.ctrTranRifle - until then, RCVR's panel).
#pragma once
#include "art.h"                 // CtrTri: one triangle of a display
// tex: 0 the DC-17m's digits and bars (art.cpp), else the game texture kCtrTexName[tex] (hudarmstextures.utx).
// t: the triangles, or nullptr for the heavy repeater's own (CtrTris).
struct CtrGun { const char* match; const char* name; int tex; const CtrTri* t; int n; };
static const char* const kCtrTexName[4] = { nullptr, "TranRifleClipCount", "ShotgunAmmo", "bowAmmo" };
static const CtrTri kCtrSMGAttachment[] = {   // Trandoshan SMG
    { { { 9.162f, 3.816f, 7.497f }, { 11.289f, 3.814f, 7.495f }, { 11.291f, 3.812f, 10.225f } }, { { -0.0131f, 0.6190f }, { -0.0867f, 0.6190f }, { -0.0867f, 0.5085f } }, 0, 0 },
    { { { 9.165f, 3.814f, 10.227f }, { 9.162f, 3.816f, 7.497f }, { 11.291f, 3.812f, 10.225f } }, { { -0.0131f, 0.5085f }, { -0.0131f, 0.6190f }, { -0.0867f, 0.5085f } }, 0, 0 },
    { { { 6.944f, 3.815f, 10.229f }, { 6.942f, 3.817f, 7.499f }, { 9.071f, 3.814f, 10.227f } }, { { -0.0131f, 0.5085f }, { -0.0131f, 0.6190f }, { -0.0867f, 0.5085f } }, 1, 0 },
    { { { 6.942f, 3.817f, 7.499f }, { 9.068f, 3.816f, 7.497f }, { 9.071f, 3.814f, 10.227f } }, { { -0.0131f, 0.6190f }, { -0.0867f, 0.6190f }, { -0.0867f, 0.5085f } }, 1, 0 },
    { { { 4.671f, 3.816f, 10.231f }, { 4.668f, 3.818f, 7.501f }, { 6.797f, 3.815f, 10.229f } }, { { -0.0131f, 0.5085f }, { -0.0131f, 0.6190f }, { -0.0867f, 0.5085f } }, 2, 0 },
    { { { 4.668f, 3.818f, 7.501f }, { 6.794f, 3.817f, 7.499f }, { 6.797f, 3.815f, 10.229f } }, { { -0.0131f, 0.6190f }, { -0.0867f, 0.6190f }, { -0.0867f, 0.5085f } }, 2, 0 },
};
static const CtrTri kCtrShotgunAttachment[] = {   // Trandoshan shotgun
    { { { 25.769f, 4.630f, 8.101f }, { 28.498f, 4.618f, 8.106f }, { 25.765f, 2.215f, 8.182f } }, { { 0.9917f, 1.0000f }, { 0.9151f, 1.0000f }, { 0.9917f, 0.0000f } }, 1, 1 },
    { { { 28.499f, 4.614f, 8.107f }, { 28.487f, 2.210f, 8.182f }, { 25.767f, 2.212f, 8.182f } }, { { 0.9151f, 1.0000f }, { 0.9151f, 0.0000f }, { 0.9917f, 0.0000f } }, 1, 1 },
    { { { 22.910f, 4.633f, 8.119f }, { 25.632f, 4.627f, 8.102f }, { 22.906f, 2.206f, 8.148f } }, { { 0.9917f, 1.0000f }, { 0.9151f, 1.0000f }, { 0.9917f, 0.0000f } }, 2, 1 },
    { { { 25.632f, 4.627f, 8.102f }, { 25.627f, 2.212f, 8.182f }, { 22.906f, 2.206f, 8.148f } }, { { 0.9151f, 1.0000f }, { 0.9151f, 0.0000f }, { 0.9917f, 0.0000f } }, 2, 1 },
};
static const CtrTri kCtrConcussionRifle[] = {   // Concussion rifle
    { { { 9.087f, 1.102f, 13.699f }, { 9.096f, -0.628f, 13.696f }, { 4.506f, -0.780f, 12.437f } }, { { 0.9010f, 0.0630f }, { 0.9920f, 0.0630f }, { 0.9920f, 1.0030f } }, 1, 2 },
    { { { 9.087f, 1.102f, 13.699f }, { 4.506f, -0.780f, 12.437f }, { 4.497f, 0.950f, 12.440f } }, { { 0.9010f, 0.0630f }, { 0.9920f, 1.0030f }, { 0.9010f, 1.0030f } }, 1, 2 },
    { { { 9.097f, -0.894f, 13.695f }, { 9.106f, -2.625f, 13.692f }, { 4.516f, -2.777f, 12.433f } }, { { 0.9010f, 0.0630f }, { 0.9920f, 0.0630f }, { 0.9920f, 1.0030f } }, 2, 2 },
    { { { 9.097f, -0.894f, 13.695f }, { 4.516f, -2.777f, 12.433f }, { 4.507f, -1.047f, 12.436f } }, { { 0.9010f, 0.0630f }, { 0.9920f, 1.0030f }, { 0.9010f, 1.0030f } }, 2, 2 },
};
static const CtrTri kCtrBowcaster[] = {   // Wookiee bowcaster
    { { { 7.456f, 5.000f, 11.250f }, { 7.724f, 3.504f, 11.250f }, { 7.724f, 3.504f, 8.550f } }, { { 0.9110f, 0.1140f }, { 0.9940f, 0.1140f }, { 0.9940f, 0.7560f } }, 2, 0 },
    { { { 7.456f, 5.000f, 11.250f }, { 7.724f, 3.504f, 8.550f }, { 7.456f, 5.000f, 8.550f } }, { { 0.9110f, 0.1140f }, { 0.9940f, 0.7560f }, { 0.9110f, 0.7560f } }, 2, 0 },
    { { { 7.176f, 6.563f, 11.250f }, { 7.444f, 5.066f, 11.250f }, { 7.444f, 5.066f, 8.550f } }, { { 0.9110f, 0.1140f }, { 0.9940f, 0.1140f }, { 0.9940f, 0.7560f } }, 1, 0 },
    { { { 7.176f, 6.563f, 11.250f }, { 7.444f, 5.066f, 8.550f }, { 7.176f, 6.563f, 8.550f } }, { { 0.9110f, 0.1140f }, { 0.9940f, 0.7560f }, { 0.9110f, 0.7560f } }, 1, 0 },
    { { { 7.176f, 6.563f, 12.950f }, { 7.724f, 3.504f, 12.950f }, { 7.724f, 3.504f, 11.650f } }, { { 0.5100f, 0.7650f }, { 0.9900f, 0.7650f }, { 0.9900f, 1.0000f } }, 3, 0 },
    { { { 7.176f, 6.563f, 12.950f }, { 7.724f, 3.504f, 11.650f }, { 7.176f, 6.563f, 11.650f } }, { { 0.5100f, 0.7650f }, { 0.9900f, 1.0000f }, { 0.5100f, 1.0000f } }, 3, 0 },
    { { { 36.650f, -1.349f, 12.136f }, { 14.817f, -1.665f, 11.912f }, { 14.821f, -0.203f, 11.912f } }, { { 0.9900f, 0.0918f }, { 0.5100f, 0.0919f }, { 0.5100f, 0.0487f } }, 4, 3 },
    { { { 36.650f, -0.135f, 12.136f }, { 36.650f, -1.349f, 12.136f }, { 14.821f, -0.203f, 11.912f } }, { { 0.9900f, 0.0486f }, { 0.9900f, 0.0918f }, { 0.5100f, 0.0487f } }, 4, 3 },
    { { { 36.650f, 0.175f, 12.136f }, { 14.822f, 0.206f, 11.912f }, { 36.650f, 1.396f, 12.070f } }, { { 0.9900f, 0.0486f }, { 0.5100f, 0.0487f }, { 0.9900f, 0.0055f } }, 4, 3 },
    { { { 14.822f, 0.206f, 11.912f }, { 14.827f, 1.708f, 11.849f }, { 36.650f, 1.396f, 12.070f } }, { { 0.5100f, 0.0487f }, { 0.5100f, 0.0055f }, { 0.9900f, 0.0055f } }, 4, 3 },
};
static const CtrTri kCtrDC15Attachment[] = {   // DC-15s pistol
    { { { -12.037f, -2.381f, 7.063f }, { -12.051f, 0.081f, 7.534f }, { -11.865f, -2.319f, 7.548f } }, { { 0.5100f, 0.7877f }, { 0.7467f, 0.7511f }, { 0.5100f, 0.7511f } }, 3, 0 },
    { { { -12.037f, -2.381f, 7.063f }, { -12.217f, 0.079f, 7.041f }, { -12.051f, 0.081f, 7.534f } }, { { 0.5100f, 0.7877f }, { 0.7467f, 0.7877f }, { 0.7467f, 0.7511f } }, 3, 0 },
    { { { -12.034f, 2.516f, 7.038f }, { -12.051f, 0.081f, 7.534f }, { -12.217f, 0.079f, 7.041f } }, { { 0.9900f, 0.7877f }, { 0.7467f, 0.7511f }, { 0.7467f, 0.7877f } }, 3, 0 },
    { { { -11.867f, 2.454f, 7.509f }, { -12.051f, 0.081f, 7.534f }, { -12.034f, 2.516f, 7.038f } }, { { 0.9900f, 0.7511f }, { 0.7467f, 0.7511f }, { 0.9900f, 0.7877f } }, 3, 0 },
};
static const CtrGun kCtrGuns[] = {
    { "TrandoshanRifle", "LS-150 heavy repeater", 1, nullptr, 6 },            // (its model's own: art.cpp)
    { "SMGAttachment", "Trandoshan SMG", 0, kCtrSMGAttachment, 6 },
    { "ShotgunAttachment", "Trandoshan shotgun", 2, kCtrShotgunAttachment, 4 },
    { "ConcussionRifle", "Concussion rifle", 1, kCtrConcussionRifle, 4 },
    { "Bowcaster", "Wookiee bowcaster", 3, kCtrBowcaster, 10 },
    { "DC15Attachment", "DC-15s pistol", 0, kCtrDC15Attachment, 4 },
};
static const int kNumCtrGuns = sizeof(kCtrGuns) / sizeof(kCtrGuns[0]);
// A gun's display triangles (nullptr: not read from the game yet, or couldn't be)
static inline const CtrTri* CtrTris(const CtrGun* cg)
{
    if (!cg) return nullptr;
    if (cg->t) return cg->t;
    return (Art_Ready() & ART_PARTS) ? g_art.ctrTranRifle : nullptr;
}
