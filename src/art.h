// RCVR - the game's own models and textures that RCVR draws with: the commando's gloves and the knife, his hands on
// each gun, the clone guns' ammo counters, the DC-17m's power cells, the anti-armour round, the Trandoshan guns'
// magazines and the sniper scope's overlay - and what RCVR measures on the game's models: the finger bones and poses
// of the full body's own hands, which vertices of each gun model make the parts it takes apart (the DC-17m's modules
// and barrel, the magazines, slides and drums), and the heavy repeater's counter.
//
// None of it is built into RCVR. art.cpp reads it when the game starts, from the player's own copy of the game
// (GameData\Animations\hudarms.ukx, Textures\hudarmstextures.utx, pickuptextures.utx, framefx.utx and
// StaticMeshes\weapons.usx), and makes from it exactly what RCVR used to carry: the same vertices, normals, texture
// coordinates and pixels. Until a piece is ready (or if it can't be read) the code that draws it does without:
// the plain gloves instead of the commando's, no magazine in the hand, no overlay in the scope, the guns in one piece.
#pragma once
#include <stdint.h>

// ---- what's made (the layouts the drawing code uses)
struct HBone { int parent; float lp[3]; float qOpen[4]; float qClose[4]; float bR[9]; float bP[3]; int group; };
struct HVert { float p[3], n[3], u, v; unsigned char b[3]; float w[3]; };
struct GVert { float p[3], n[3], u, v; };
struct GripMesh { const GVert* v; int nv; const unsigned short* idx; int ni; float bottom[3]; };
// Ammo counter panels in each gun model's own frame (the exported, Y-mirrored frame the grip hands use).
// ch: 0 = hundreds digit, 1 = tens, 2 = ones, 3 = charge / clip bar. u, v are the panel's base UVs before the panner offset.
struct DVert { float p[3]; float u, v; int ch; };
struct GunDispMesh { const DVert* v; int n; };
struct MagVert { float p[3], n[3], u, v; };
struct MagMesh { const MagVert* v; int n; float bone[3]; float lo[3], hi[3]; };
typedef MagVert RoundVert;
struct TrMagMesh { const MagVert* v; int n; const unsigned int* tex; int tw, th; };
// The full body's own hand on each gun (ue2.cpp), as the game's first-person arms hold it: the hand it's made for (0 left,
// 1 right), the wrist in the grip mesh's frame (turn: row-major; place: mesh units), its fingers' local rotations (the
// glove's bones, x y z w) and the handle's bottom in the fist.
struct BodyGrip { int side; float wR[9]; float wT[3]; float q[15][4]; float bottom[3]; };
// A part of a gun's third-person model (main.cpp ModulePoint): the model's own vertex places that make it (engine model
// space: x forward, y right, z up) and their box (lo xyz, hi xyz).
struct PartPts { const float (*p)[3]; int n; float box[6]; };
enum { PART_SNIPER, PART_AA, PART_BARREL, PART_SMGCLIP, PART_SMGLATCH, PART_SGSLIDE, PART_SGSHELLS, PART_CCCELL, PART_CCGRIP,
       PART_BCSHELL, PART_RLDRUM, PART_RLROCKETS, PART_RLROCKA, PART_N };
// The underside of a gun's third-person model (motion.cpp GunUnderside: where your other hand holds it from below), from
// its triangles: at x0 + i * step along the barrel (engine model space: x forward, z up), the lowest point of its surface
// within a narrow band either side of its centre line (y = yc) - not inside it, as the nearest vertices could put it.
static const int kNumUnder = 12, kUnderMax = 200;
struct GunUnder { char mesh[24]; float x0, step, yc; int n; float z[kUnderMax]; };
// One triangle of a gun's ammo display (motion.cpp, counter_data.h): its corners in the gun model's frame (exported
// axes, model units, a little out from its surface), its texture coordinates before the game's panner moves them, which
// panner that is (0 hundreds, 1 tens, 2 ones: PannerDigit100/10/1; 3 PannerCharge; 4 PannerClip), and the part of the
// gun it's on (0 the gun, 1 the shotgun's barrel assembly, 2 the concussion rifle's body, 3 the bowcaster's bar).
struct CtrTri { float p[3][3]; float uv[3][2]; unsigned char ch, part; };

// ---- sizes (as the game's files make them: a piece whose counts come out different isn't used) and measurements
static const float kHandLen = 24.745f;             // mesh units, wrist to middle fingertip
static const int kHandBones = 16, kHandVerts = 310, kHandIdx = 1464;
static const int kKnifeVerts = 43, kKnifeIdx = 180;
static const float kKnifeRetract[3] = { -9.7817f, -0.58542f, 0.12688f };   // how far the blade slides back in
static const int kHandTexW = 512, kHandTexH = 512;
static const int kNumGripMeshes = 10;              // 0 rifle grip, 1 pistol grip, 2-7 the Trandoshan, Wookiee and Geonosian guns, 8-9 left hands
static const int kAmmoTexW = 256, kAmmoTexH = 256; // premultiplied alpha, A8R8G8B8
static const int kMagTexW = 256, kMagTexH = 256;
static const int kRoundVerts = 786, kRoundMax = 4096;
static const float kRoundRadius = 2.7202f, kRoundNose = 9.5582f, kRoundTail = -9.4800f;   // the round's size (model units)
static const int kRoundTexW = 256, kRoundTexH = 256;
static const int kNumTrMagMesh = 4;                // TrandoshanRifle, (the SMG: none), TrandoshanShotgun, TrandoshanConc
static const int kScopeOvW = 512, kScopeOvH = 512;
static const float kScopeOvSemiU = 0.257f, kScopeOvSemiV = 0.343f;          // the overlay's clear circle (drawn for 4:3)

// ---- the pieces (Art_Ready)
enum {
    ART_GLOVE    = 1,      // the commando's glove (mesh, bones, texture) and the wrist knife
    ART_GRIPS    = 2,      // his hand on each gun
    ART_DISPLAYS = 4,      // the clone guns' ammo counter panels and their texture
    ART_CELLS    = 8,      // the DC-17m's power cells and their texture
    ART_ROUND    = 16,     // the anti-armour round and its texture
    ART_TRMAGS   = 32,     // the Trandoshan guns' magazines and their textures
    ART_SCOPE    = 64,     // the sniper scope's overlay
    ART_PARTS    = 128,    // the gun models' parts (and the heavy repeater's counter)
    ART_UNDER    = 256,    // the guns' undersides (where the other hand holds them)
    ART_ALL      = 511
};
// ART_GLOVE also brings the body's own hands their bones and free-hand poses (handBone: lp, qOpen, qClose, the
// glove's frame in bone 0's bR / bP); ART_GRIPS their grips (bodyGrip).

struct Art {
    HBone handBone[kHandBones];
    HVert handVert[kHandVerts];
    unsigned short handIndex[kHandIdx];
    unsigned int handTex[kHandTexW * kHandTexH];
    GVert knifeVert[kKnifeVerts];
    unsigned short knifeIndex[kKnifeIdx];
    GripMesh grip[kNumGripMeshes];
    GVert gripVert[3200];
    unsigned short gripIndex[14400];
    GunDispMesh gunDisp[4];
    DVert dispVert[456];
    unsigned int ammoTex[kAmmoTexW * kAmmoTexH];
    MagMesh magMesh[2];
    MagVert magVert[3000];                         // (936 in the game's own; a mod's model can have more)
    unsigned int magTex[kMagTexW * kMagTexH];
    RoundVert roundVert[kRoundMax];
    int roundN;                                    // (kRoundVerts in the game's own; a mod's model can differ, v170)
    unsigned int roundTex[kRoundTexW * kRoundTexH];
    TrMagMesh trMag[kNumTrMagMesh];
    MagVert trVert[4096];
    unsigned int trRifleTex[256 * 128], trShellTex[128 * 128], trCellTex[128 * 256];
    unsigned int scopeOv[kScopeOvW * kScopeOvH];   // rgb: added on top of the view; alpha: how bright the view stays under it
    BodyGrip bodyGrip[kNumGripMeshes];
    PartPts part[PART_N];
    float partPt[40000][3];
    CtrTri ctrTranRifle[6];                        // the heavy repeater's counter (its model's own display)
    GunUnder under[kNumUnder];                     // the guns' undersides (ART_UNDER)
    int nUnder;
};
extern Art g_art;

int  Art_Ready();                                  // the pieces made so far (ART_*); none until they're read
void Art_Start();                                  // (main.cpp, once) read them, on a thread of their own
// The reader itself (the test harness calls it directly): the game's GameData folder (ending in a slash or a
// backslash), where to put what it makes, and a log. Returns the pieces it made.
typedef void (*ArtLogFn)(const char* fmt, ...);
int  Art_Load(const char* gameData, Art& out, ArtLogFn log);
