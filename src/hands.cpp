// RCVR - clone-trooper style gloves for both controllers, drawn straight into each eye's
// image with the game's own camera and projection, so they sit correctly in the 3D scene
// (depth-tested against the world and the gun when drawn from the weapon hook).
//
// The glove is a small procedural low-poly model: armoured gauntlet, palm, back-of-hand
// plate, three-segment fingers and a two-segment thumb. Finger curl comes from the Quest
// Touch sensors (trigger, grip, thumb rest) via motion.cpp.
#include "common.h"
#include <math.h>
#include <string.h>
#include "art.h"            // the game's own gloves, grip hands, counters, cells, round and magazines - read from the
                            // player's copy of the game when it starts (art.cpp); each drawn once it's there

static const float kPi = 3.14159265358979f;
static const float kDeg = kPi / 180.0f;

struct HV3 { float x, y, z; };
static HV3   hv(float x, float y, float z) { HV3 r = { x, y, z }; return r; }
static HV3   hadd(HV3 a, HV3 b) { return hv(a.x + b.x, a.y + b.y, a.z + b.z); }
static HV3   hsub(HV3 a, HV3 b) { return hv(a.x - b.x, a.y - b.y, a.z - b.z); }
static HV3   hmul(HV3 a, float s) { return hv(a.x * s, a.y * s, a.z * s); }
static float hdot(HV3 a, HV3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
static HV3   hcross(HV3 a, HV3 b) { return hv(a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x); }
static HV3   hnorm(HV3 a) { float l = sqrtf(hdot(a, a)); return l > 1e-6f ? hmul(a, 1.0f / l) : hv(0, 0, 1); }

struct Vtx { float x, y, z; DWORD c; };
static Vtx  g_v[4096];
static int  g_nv = 0;
static bool g_drawn[2];

void Hands_ResetEye(int eye) { g_drawn[eye & 1] = false; }

// ---- model building (hand space, metres: X = fingers forward, Y = toward the pinky, Z = back of hand)
struct Frame { HV3 o, x, y, z; };     // a local frame inside the hand

// Current hand -> world mapping and lighting
static HV3   W_pos, W_X, W_Y, W_Z, W_light;
static float W_scale;
static bool  W_mirror;

static HV3 ToWorld(HV3 p)
{
    if (W_mirror) p.y = -p.y;
    HV3 w = hadd(hadd(hmul(W_X, p.x), hmul(W_Y, p.y)), hmul(W_Z, p.z));
    return hadd(W_pos, hmul(w, W_scale));
}

static DWORD Shade(DWORD base, HV3 n)
{
    float d = hdot(n, W_light);
    float k = 0.38f + 0.62f * (d > 0 ? d : 0) + 0.10f * (d < 0 ? -d : 0);   // a little bounce light
    if (k > 1.0f) k = 1.0f;
    DWORD r = (DWORD)(((base >> 16) & 0xFF) * k), g = (DWORD)(((base >> 8) & 0xFF) * k), b = (DWORD)((base & 0xFF) * k);
    return 0xFF000000u | (r << 16) | (g << 8) | b;
}

static void Tri(HV3 a, HV3 b, HV3 c, DWORD col)
{
    if (g_nv + 3 > (int)(sizeof(g_v) / sizeof(g_v[0]))) return;
    HV3 wa = ToWorld(a), wb = ToWorld(b), wc = ToWorld(c);
    HV3 n = hnorm(hcross(hsub(wb, wa), hsub(wc, wa)));
    DWORD s = Shade(col, n);
    // two-sided lighting: use the side facing the light
    DWORD s2 = Shade(col, hmul(n, -1.0f));
    if (((s2 >> 8) & 0xFF) > ((s >> 8) & 0xFF)) s = s2;
    g_v[g_nv++] = { wa.x, wa.y, wa.z, s };
    g_v[g_nv++] = { wb.x, wb.y, wb.z, s };
    g_v[g_nv++] = { wc.x, wc.y, wc.z, s };
}

// Box centred in frame f with half extents (hx along f.x, hy along f.y, hz along f.z).
// `taper` shrinks the far (+x) end for a more organic look.
static void Box(const Frame& f, float hx, float hy, float hz, DWORD col, float taper = 1.0f)
{
    HV3 c[8];
    for (int i = 0; i < 8; ++i) {
        float sx = (i & 1) ? 1.0f : -1.0f, sy = (i & 2) ? 1.0f : -1.0f, sz = (i & 4) ? 1.0f : -1.0f;
        float t = sx > 0 ? taper : 1.0f;
        c[i] = hadd(f.o, hadd(hadd(hmul(f.x, sx * hx), hmul(f.y, sy * hy * t)), hmul(f.z, sz * hz * t)));
    }
    static const int q[6][4] = { {0,2,6,4}, {1,5,7,3}, {0,4,5,1}, {2,3,7,6}, {0,1,3,2}, {4,6,7,5} };
    for (int i = 0; i < 6; ++i) {
        Tri(c[q[i][0]], c[q[i][1]], c[q[i][2]], col);
        Tri(c[q[i][0]], c[q[i][2]], c[q[i][3]], col);
    }
}

static Frame MakeFrame(HV3 o, HV3 dir, HV3 upHint)
{
    Frame f; f.o = o; f.x = hnorm(dir);
    f.y = hnorm(hcross(upHint, f.x));
    f.z = hcross(f.x, f.y);
    return f;
}

static const DWORD kGlove = 0x2C2D31, kGloveDark = 0x1E1F22, kArmor = 0xD8D5CB, kPlate = 0xB9B8B0, kAccent = 0x8A8F96;

// One finger: base point, lateral offset, segment lengths, curl 0..1
static void Finger(HV3 base, const float len[3], float width, float curl, float spread)
{
    HV3 dir = hnorm(hv(cosf(spread), sinf(spread), 0));
    HV3 side = hnorm(hcross(hv(0, 0, 1), dir));          // lateral axis
    HV3 up = hv(0, 0, 1);
    float angles[3] = { 70.0f * curl, 95.0f * curl, 65.0f * curl };
    HV3 p = base;
    float acc = 0;
    for (int s = 0; s < 3; ++s) {
        acc += angles[s] * kDeg;
        // bend toward the palm (-Z) around the lateral axis
        HV3 d = hadd(hmul(dir, cosf(acc)), hmul(up, -sinf(acc)));
        HV3 u = hadd(hmul(dir, sinf(acc)), hmul(up, cosf(acc)));
        Frame f; f.x = d; f.y = side; f.z = u;
        f.o = hadd(p, hmul(d, len[s] * 0.5f));
        float w = width * (1.0f - 0.08f * s);
        Box(f, len[s] * 0.5f + 0.002f, w * 0.5f, w * 0.5f, s == 2 ? kGloveDark : kGlove, 0.92f);
        if (s == 0) {                                     // knuckle armour on the first segment
            Frame k = f; k.o = hadd(f.o, hmul(u, w * 0.45f));
            Box(k, len[s] * 0.32f, w * 0.42f, 0.0025f, kPlate);
        }
        p = hadd(p, hmul(d, len[s]));
    }
}

static void BuildHand(const HandFrame& h)
{
    W_pos = hv(h.pos[0], h.pos[1], h.pos[2]);
    W_X = hv(h.X[0], h.X[1], h.X[2]); W_Y = hv(h.Y[0], h.Y[1], h.Y[2]); W_Z = hv(h.Z[0], h.Z[1], h.Z[2]);
    W_scale = h.scale;
    W_mirror = h.left;

    Frame id; id.o = hv(0, 0, 0); id.x = hv(1, 0, 0); id.y = hv(0, 1, 0); id.z = hv(0, 0, 1);
    // palm and back-of-hand plate
    Box(id, 0.044f, 0.044f, 0.014f, kGlove, 0.95f);
    Frame plate = id; plate.o = hv(0.004f, 0.002f, 0.016f);
    Box(plate, 0.034f, 0.036f, 0.004f, kPlate, 0.9f);
    // gauntlet / forearm armour
    Frame cuff = id; cuff.o = hv(-0.062f, 0, 0.002f);
    Box(cuff, 0.022f, 0.040f, 0.026f, kAccent);
    Frame fore = id; fore.o = hv(-0.15f, 0, 0.004f);
    Box(fore, 0.070f, 0.036f, 0.032f, kArmor, 1.12f);
    Frame band = id; band.o = hv(-0.098f, 0, 0.004f);
    Box(band, 0.006f, 0.039f, 0.035f, kGloveDark);

    // fingers: index (thumb side, -Y) ... pinky (+Y)
    const float L_index[3]  = { 0.044f, 0.026f, 0.021f };
    const float L_middle[3] = { 0.047f, 0.029f, 0.022f };
    const float L_ring[3]   = { 0.044f, 0.027f, 0.021f };
    const float L_pinky[3]  = { 0.036f, 0.021f, 0.018f };
    Finger(hv(0.042f, -0.030f, 0.0f), L_index,  0.0185f, h.curlIndex, -0.05f);
    Finger(hv(0.045f, -0.010f, 0.0f), L_middle, 0.0190f, h.curlGrip,   0.0f);
    Finger(hv(0.043f,  0.010f, 0.0f), L_ring,   0.0180f, h.curlGrip,   0.04f);
    Finger(hv(0.037f,  0.029f, 0.0f), L_pinky,  0.0160f, h.curlGrip,   0.09f);

    // thumb: swings across the palm and bends as it curls
    float t = h.curlThumb;
    float yaw = (-45.0f + 35.0f * t) * kDeg;              // from pointing outward toward pointing across
    float pitch = (15.0f + 35.0f * t) * kDeg;             // down toward the palm
    HV3 base = hv(0.006f, -0.040f, -0.006f);
    HV3 d0 = hnorm(hv(cosf(yaw) * cosf(pitch), sinf(yaw) * cosf(pitch), -sinf(pitch)));
    Frame t0 = MakeFrame(hadd(base, hmul(d0, 0.019f)), d0, hv(0, 0, 1));
    Box(t0, 0.021f, 0.0105f, 0.0105f, kGlove, 0.92f);
    HV3 p1 = hadd(base, hmul(d0, 0.038f));
    float bend = (20.0f + 40.0f * t) * kDeg;
    HV3 d1 = hnorm(hadd(hmul(d0, cosf(bend)), hmul(hnorm(hv(0.2f, 0.4f, -1.0f)), sinf(bend))));
    Frame t1 = MakeFrame(hadd(p1, hmul(d1, 0.015f)), d1, hv(0, 0, 1));
    Box(t1, 0.016f, 0.0095f, 0.0095f, kGloveDark, 0.9f);
}


// ---- the game's commando gloves (from hudarms.ukx): a fully boned left hand (mirrored for the right)
// whose fingers curl from the controller's touch sensors, and the right hand's gun grip for the gun hand.
struct TVtx { float x, y, z; DWORD c; float u, v; };
static TVtx g_tv[8192];
static int  g_ntv = 0;
static IDirect3DTexture9* g_gloveTex = nullptr;
static IDirect3DDevice9*  g_gloveTexDev = nullptr;

static void QMat(const float q[4], float m[9])
{
    float x = q[0], y = q[1], z = q[2], w = q[3];
    m[0] = 1 - 2 * (y * y + z * z); m[1] = 2 * (x * y - z * w);     m[2] = 2 * (x * z + y * w);
    m[3] = 2 * (x * y + z * w);     m[4] = 1 - 2 * (x * x + z * z); m[5] = 2 * (y * z - x * w);
    m[6] = 2 * (x * z - y * w);     m[7] = 2 * (y * z + x * w);     m[8] = 1 - 2 * (x * x + y * y);
}
static void QSlerp(const float a[4], const float b0[4], float t, float o[4])
{
    float b[4] = { b0[0], b0[1], b0[2], b0[3] };
    float d = a[0] * b[0] + a[1] * b[1] + a[2] * b[2] + a[3] * b[3];
    if (d < 0) { d = -d; for (int i = 0; i < 4; ++i) b[i] = -b[i]; }
    float ka, kb;
    if (d > 0.9995f) { ka = 1 - t; kb = t; }
    else { float th = acosf(d), s = sinf(th); ka = sinf((1 - t) * th) / s; kb = sinf(t * th) / s; }
    float l = 0;
    for (int i = 0; i < 4; ++i) { o[i] = ka * a[i] + kb * b[i]; l += o[i] * o[i]; }
    l = 1.0f / sqrtf(l); for (int i = 0; i < 4; ++i) o[i] *= l;
}
static void M3Mul(const float a[9], const float b[9], float o[9])
{
    for (int r = 0; r < 3; ++r) for (int c = 0; c < 3; ++c)
        o[r * 3 + c] = a[r * 3] * b[c] + a[r * 3 + 1] * b[3 + c] + a[r * 3 + 2] * b[6 + c];
}
static void M3V(const float m[9], const float v[3], float o[3])
{
    o[0] = m[0] * v[0] + m[1] * v[1] + m[2] * v[2];
    o[1] = m[3] * v[0] + m[4] * v[1] + m[5] * v[2];
    o[2] = m[6] * v[0] + m[7] * v[1] + m[8] * v[2];
}
static void M3TV(const float m[9], const float v[3], float o[3])   // transpose * v
{
    o[0] = m[0] * v[0] + m[3] * v[1] + m[6] * v[2];
    o[1] = m[1] * v[0] + m[4] * v[1] + m[7] * v[2];
    o[2] = m[2] * v[0] + m[5] * v[1] + m[8] * v[2];
}
static DWORD ShadeGrey(HV3 n)
{
    float d = hdot(n, W_light);
    float k = 0.42f + 0.58f * (d > 0 ? d : 0) + 0.12f * (d < 0 ? -d : 0);
    if (k > 1.0f) k = 1.0f;
    DWORD g = (DWORD)(k * 255.0f);
    return 0xFF000000u | (g << 16) | (g << 8) | g;
}
// His hand on that gun was made (art.cpp; v165: each gun's on its own).
bool GripMade(int kind)
{
    return (Art_Ready() & ART_GRIPS) && g_art.grip[(kind >= 0 && kind < kNumGripMeshes) ? kind : 0].nv > 0;
}
static void EnsureGloveTexture(IDirect3DDevice9* dev)
{
    if (!(Art_Ready() & ART_GLOVE)) return;             // (not read yet: the plain glove meanwhile)
    if (g_gloveTex && g_gloveTexDev == dev) return;
    if (g_gloveTex) g_gloveTex->Release();          // made on the old device
    g_gloveTex = nullptr; g_gloveTexDev = dev;
    int levels = 1; for (int s = kHandTexW; s > 1; s >>= 1) ++levels;
    if (FAILED(RCVR_MakeTexture(dev, kHandTexW, kHandTexH, levels, D3DFMT_A8R8G8B8, &g_gloveTex))) {
        g_gloveTex = nullptr; Log("Gloves: could not create the glove texture"); return;
    }
    // level 0 from the game's texture, then box-filtered mip levels
    static unsigned int buf[2][kHandTexW * kHandTexH];
    memcpy(buf[0], g_art.handTex, sizeof(unsigned int) * kHandTexW * kHandTexH);
    int w = kHandTexW, h = kHandTexH, cur = 0;
    for (int lv = 0; lv < levels; ++lv) {
        D3DLOCKED_RECT lr;
        if (SUCCEEDED(g_gloveTex->LockRect(lv, &lr, nullptr, 0))) {
            for (int y = 0; y < h; ++y) memcpy((uint8_t*)lr.pBits + y * lr.Pitch, &buf[cur][y * w], w * 4);
            g_gloveTex->UnlockRect(lv);
        }
        if (w == 1 && h == 1) break;
        int nw = w > 1 ? w / 2 : 1, nh = h > 1 ? h / 2 : 1;
        for (int y = 0; y < nh; ++y) for (int x = 0; x < nw; ++x) {
            unsigned int acc[4] = {};
            for (int dy = 0; dy < 2; ++dy) for (int dx = 0; dx < 2; ++dx) {
                unsigned int p = buf[cur][(y * 2 + dy < h ? y * 2 + dy : h - 1) * w + (x * 2 + dx < w ? x * 2 + dx : w - 1)];
                for (int c = 0; c < 4; ++c) acc[c] += (p >> (c * 8)) & 0xFF;
            }
            unsigned int o = 0; for (int c = 0; c < 4; ++c) o |= ((acc[c] / 4) & 0xFF) << (c * 8);
            buf[cur ^ 1][y * nw + x] = o;
        }
        cur ^= 1; w = nw; h = nh;
    }
    RCVR_TextureFilled(dev, &g_gloveTex);
    if (g_gloveTex) Log("Gloves: commando glove texture made (%dx%d, from the game's HudArms texture)", kHandTexW, kHandTexH);
}
static void PutTV(HV3 p, HV3 n, float u, float v)
{
    if (g_ntv >= (int)(sizeof(g_tv) / sizeof(g_tv[0]))) return;
    TVtx& t = g_tv[g_ntv++]; t.x = p.x; t.y = p.y; t.z = p.z; t.c = ShadeGrey(n); t.u = u; t.v = v;
}

static void BuildKnife(const HandFrame& h, float ms, float dz = 0.0f);
// Boned glove: canonical hand space is x = toward the fingers, y = toward the pinky, z = back of the hand.
static void BuildCommandoHand(const HandFrame& h)
{
    HV3 X = hv(h.X[0], h.X[1], h.X[2]), Z = hv(h.Z[0], h.Z[1], h.Z[2]);
    HV3 P = hv(h.Y[0], h.Y[1], h.Y[2]); if (h.left) P = hmul(P, -1.0f);     // pinky direction in the world
    HV3 O = hv(h.pos[0], h.pos[1], h.pos[2]);
    float ms = h.scale * 0.19f / kHandLen;                                   // real hand: 19 cm wrist to fingertip
    float curl[3] = { h.curlThumb, h.curlIndex, h.curlGrip };
    // pose the bones
    static float GR[32][9], GP[32][3];
    for (int i = 0; i < kHandBones; ++i) {
        const HBone& b = g_art.handBone[i];
        if (b.parent < 0) { memcpy(GR[i], b.bR, sizeof(GR[i])); memcpy(GP[i], b.bP, sizeof(GP[i])); continue; }
        float t = 0.12f + 0.88f * curl[b.group < 0 ? 2 : b.group];
        float q[4], r[9]; QSlerp(b.qOpen, b.qClose, t, q); QMat(q, r);
        M3Mul(GR[b.parent], r, GR[i]);
        float lp[3]; M3V(GR[b.parent], b.lp, lp);
        for (int k = 0; k < 3; ++k) GP[i][k] = GP[b.parent][k] + lp[k];
    }
    // skin
    static HV3 wp[kHandVerts], wn[kHandVerts];
    for (int v = 0; v < kHandVerts; ++v) {
        const HVert& hvx = g_art.handVert[v];
        float p[3] = {}, n[3] = {};
        for (int j = 0; j < 3; ++j) {
            float w = hvx.w[j]; if (w <= 0) continue;
            const HBone& b = g_art.handBone[hvx.b[j]];
            float d[3] = { hvx.p[0] - b.bP[0], hvx.p[1] - b.bP[1], hvx.p[2] - b.bP[2] }, l[3], o[3];
            M3TV(b.bR, d, l); M3V(GR[hvx.b[j]], l, o);
            float ln[3], on[3]; M3TV(b.bR, hvx.n, ln); M3V(GR[hvx.b[j]], ln, on);
            for (int k = 0; k < 3; ++k) { p[k] += w * (o[k] + GP[hvx.b[j]][k]); n[k] += w * on[k]; }
        }
        wp[v] = hadd(O, hmul(hadd(hadd(hmul(X, p[0]), hmul(P, p[1])), hmul(Z, p[2])), ms));
        wn[v] = hnorm(hadd(hadd(hmul(X, n[0]), hmul(P, n[1])), hmul(Z, n[2])));
    }
    for (int i = 0; i < kHandIdx; ++i) { int v = g_art.handIndex[i]; PutTV(wp[v], wn[v], g_art.handVert[v].u, g_art.handVert[v].v); }
    BuildKnife(h, ms);
}
// The wrist knife, sliding out of the gauntlet over the back of the fist - in the glove's frame, at the glove's size
// (or the full body's own hand's: that's the glove scaled about its middle, whose fist sits dz units lower under the
// blade than the glove's back plate).
static void BuildKnife(const HandFrame& h, float ms, float dz)
{
    if (h.knife <= 0.01f || !(Art_Ready() & ART_GLOVE)) return;
    HV3 X = hv(h.X[0], h.X[1], h.X[2]), Z = hv(h.Z[0], h.Z[1], h.Z[2]);
    HV3 P = hv(h.Y[0], h.Y[1], h.Y[2]); if (h.left) P = hmul(P, -1.0f);
    HV3 O = hv(h.pos[0], h.pos[1], h.pos[2]);
    float back = 1.0f - h.knife;
    for (int i = 0; i < kKnifeIdx; ++i) {
        const GVert& g = g_art.knifeVert[g_art.knifeIndex[i]];
        float p[3] = { g.p[0] + kKnifeRetract[0] * back, g.p[1] + kKnifeRetract[1] * back, g.p[2] + kKnifeRetract[2] * back + dz };
        HV3 wpos = hadd(O, hmul(hadd(hadd(hmul(X, p[0]), hmul(P, p[1])), hmul(Z, p[2])), ms));
        HV3 wnrm = hnorm(hadd(hadd(hmul(X, g.n[0]), hmul(P, g.n[1])), hmul(Z, g.n[2])));
        PutTV(wpos, wnrm, g.u, g.v);
    }
}

// The commando's right hand as the game poses it round a gun (rifle or pistol grip), fitted so the
// bottom of the gun's grip inside the game's fist lands on the bottom of your gun's handle.
// (Meshes are stored in the game's gun-grip frame: x = along the barrel, z = up; its y is mirrored.)
float Hands_UnitMetres() { return 0.19f / kHandLen; }

static void BuildGripHand(const HandFrame& h)
{
    const GripMesh& gm = g_art.grip[(h.gunKind >= 0 && h.gunKind < kNumGripMeshes) ? h.gunKind : 0];
    HV3 F = hv(h.gunF[0], h.gunF[1], h.gunF[2]), R = hv(h.gunR[0], h.gunR[1], h.gunR[2]), U = hv(h.gunU[0], h.gunU[1], h.gunU[2]);
    HV3 Rm = h.gunMirror ? R : hmul(R, -1.0f);         // the model's (Y-mirrored) side axis; mirrored again for a left hand
    float ws = g_cfg.worldScale;
    float ms = h.scale * 0.19f / kHandLen;
    HV3 O = hv(h.gunPalm[0], h.gunPalm[1], h.gunPalm[2]);
    if (h.gunScale > 0.0f)
        ms = h.gunScale;          // exact: the hand is in the gun model's own frame, O = the model's origin
    else
        O = hsub(O, hmul(hadd(hadd(hmul(F, gm.bottom[0]), hmul(Rm, gm.bottom[1])), hmul(U, gm.bottom[2])), ms));
    if (!h.gunSupport)                // (the gun hand's offsets: not for a support hand on the gun's own handle)
        O = hadd(O, hmul(hadd(hadd(hmul(F, g_cfg.hgFwd), hmul(U, g_cfg.hgUp)), hmul(R, h.gunMirror ? -g_cfg.hgSide : g_cfg.hgSide)), ws));
    for (int i = 0; i < gm.ni; ++i) {
        const GVert& g = gm.v[gm.idx[i]];
        HV3 p = hadd(O, hmul(hadd(hadd(hmul(F, g.p[0]), hmul(Rm, g.p[1])), hmul(U, g.p[2])), ms));
        HV3 n = hnorm(hadd(hadd(hmul(F, g.n[0]), hmul(Rm, g.n[1])), hmul(U, g.n[2])));
        PutTV(p, n, g.u, g.v);
    }
}

// ---- where each hand RCVR draws has its wrist (full body: the body's forearm goes into the glove there).
// Measured offline from the game's first-person arms, in each hand mesh's own frame: the wrist bone, the way the
// forearm leaves it (towards the elbow), the back of the hand, and how far the mesh reaches back over the wrist
// along the forearm (the glove's cuff ends 2.6 units in front of it; the rifle grip meshes carry a bit of sleeve).
struct WristRef { float p[3], fore[3], back[3], cuff; };
static const WristRef kWristGlove = 
{ {-6.947f,-0.000f,-0.000f}, {-0.9981f,-0.0597f,0.0129f}, {0.0f,0.0f,1.0f}, -2.56f };
static const WristRef kWristGrip[kNumGripMeshes] = {
  { {-14.615f,-5.304f,-4.453f}, {-1.0000f,0.0000f,0.0000f}, {-0.0000f,-1.0000f,0.0000f}, 4.24f },   // kGripRifle
  { {-17.579f,-3.864f,-5.465f}, {-1.0000f,0.0001f,0.0000f}, {-0.0001f,-1.0000f,0.0000f}, -2.56f },   // kGripPistol
  { {-14.615f,-5.304f,-4.453f}, {-1.0000f,0.0000f,0.0000f}, {-0.0000f,-1.0000f,0.0000f}, 4.68f },   // kGripUzi
  { {-14.615f,-5.304f,-4.453f}, {-1.0000f,0.0000f,0.0000f}, {-0.0000f,-1.0000f,0.0000f}, 5.42f },   // kGripShotgun
  { {-14.809f,-5.649f,-4.278f}, {-1.0000f,0.0001f,-0.0000f}, {-0.0001f,-1.0000f,-0.0000f}, -2.56f },   // kGripTranRifle
  { {-14.615f,-2.773f,-4.453f}, {-1.0000f,0.0000f,0.0000f}, {-0.0000f,-1.0000f,0.0000f}, -2.56f },   // kGripConc
  { {-14.615f,-5.304f,-4.453f}, {-1.0000f,0.0000f,0.0000f}, {-0.0000f,-1.0000f,0.0000f}, -2.56f },   // kGripBow
  { {-15.700f,-0.708f,2.102f}, {-1.0000f,-0.0000f,-0.0000f}, {-0.0000f,0.0081f,1.0000f}, -2.56f },   // kGripEliteBeam
  { {24.768f,18.360f,9.442f}, {-0.9262f,0.3641f,0.0975f}, {0.0844f,-0.0519f,0.9951f}, -2.52f },   // kGripShotgunL
  { {10.245f,22.052f,-26.472f}, {-0.9309f,0.3365f,-0.1419f}, {0.2777f,0.3997f,-0.8736f}, -2.56f },   // kGripTranRifleL
};
// The wrist end of the body's forearm for that hand: the wrist bone, moved to 1 unit inside the hand mesh's cuff;
// fore = from there towards the elbow, back = the back of the hand (world units / unit vectors).
bool Hands_WristPose(const HandFrame& h, float pos[3], float fore[3], float back[3], bool gloveOnly)
{
    if (!h.valid) return false;
    HV3 O, A, B, C; float ms; const WristRef* w;
    if (!gloveOnly && g_cfg.commandoGloves && h.gun && g_cfg.gunGripHand && GripMade(h.gunKind) && (Art_Ready() & ART_GLOVE)) {
        const GripMesh& gm = g_art.grip[(h.gunKind >= 0 && h.gunKind < kNumGripMeshes) ? h.gunKind : 0];
        w = &kWristGrip[(h.gunKind >= 0 && h.gunKind < kNumGripMeshes) ? h.gunKind : 0];
        A = hv(h.gunF[0], h.gunF[1], h.gunF[2]); C = hv(h.gunU[0], h.gunU[1], h.gunU[2]);
        HV3 R = hv(h.gunR[0], h.gunR[1], h.gunR[2]);
        B = h.gunMirror ? R : hmul(R, -1.0f);          // as BuildGripHand draws it
        float ws = g_cfg.worldScale;
        ms = h.scale * 0.19f / kHandLen;
        O = hv(h.gunPalm[0], h.gunPalm[1], h.gunPalm[2]);
        if (h.gunScale > 0.0f) ms = h.gunScale;
        else O = hsub(O, hmul(hadd(hadd(hmul(A, gm.bottom[0]), hmul(B, gm.bottom[1])), hmul(C, gm.bottom[2])), ms));
        if (!h.gunSupport) O = hadd(O, hmul(hadd(hadd(hmul(A, g_cfg.hgFwd), hmul(C, g_cfg.hgUp)), hmul(R, h.gunMirror ? -g_cfg.hgSide : g_cfg.hgSide)), ws));
    } else {                                           // the glove (BuildCommandoHand's frame; the plain glove the same)
        w = &kWristGlove;
        A = hv(h.X[0], h.X[1], h.X[2]); C = hv(h.Z[0], h.Z[1], h.Z[2]);
        B = hv(h.Y[0], h.Y[1], h.Y[2]); if (h.left) B = hmul(B, -1.0f);
        ms = h.scale * 0.19f / kHandLen;
        O = hv(h.pos[0], h.pos[1], h.pos[2]);
    }
    auto M = [&](const float* v) { return hadd(hadd(hmul(A, v[0]), hmul(B, v[1])), hmul(C, v[2])); };
    HV3 f = hnorm(M(w->fore)), bk = hnorm(M(w->back));
    HV3 p = hadd(hadd(O, hmul(M(w->p), ms)), hmul(f, (w->cuff - 1.0f) * ms));
    pos[0] = p.x; pos[1] = p.y; pos[2] = p.z; fore[0] = f.x; fore[1] = f.y; fore[2] = f.z; back[0] = bk.x; back[1] = bk.y; back[2] = bk.z;
    return true;
}

// ---- ammo counter on the gun
static IDirect3DTexture9* g_ammoTex = nullptr;
static IDirect3DDevice9*  g_ammoTexDev = nullptr;
static TVtx g_dv[1024];
static int  g_ndv = 0;
static void EnsureAmmoTexture(IDirect3DDevice9* dev)
{
    if (!(Art_Ready() & ART_DISPLAYS)) return;
    if (g_ammoTex && g_ammoTexDev == dev) return;
    if (g_ammoTex) g_ammoTex->Release();
    g_ammoTex = nullptr; g_ammoTexDev = dev;
    int levels = 1; for (int s = kAmmoTexW; s > 1; s >>= 1) ++levels;
    if (FAILED(RCVR_MakeTexture(dev, kAmmoTexW, kAmmoTexH, levels, D3DFMT_A8R8G8B8, &g_ammoTex))) {
        g_ammoTex = nullptr; Log("Ammo counter: could not create its texture"); return;
    }
    static unsigned int buf[2][kAmmoTexW * kAmmoTexH];
    memcpy(buf[0], g_art.ammoTex, sizeof(unsigned int) * kAmmoTexW * kAmmoTexH);
    int w = kAmmoTexW, h = kAmmoTexH, cur = 0;
    for (int lv = 0; lv < levels; ++lv) {
        D3DLOCKED_RECT lr;
        if (SUCCEEDED(g_ammoTex->LockRect(lv, &lr, nullptr, 0))) {
            for (int y = 0; y < h; ++y) memcpy((uint8_t*)lr.pBits + y * lr.Pitch, &buf[cur][y * w], w * 4);
            g_ammoTex->UnlockRect(lv);
        }
        if (w == 1 && h == 1) break;
        int nw = w > 1 ? w / 2 : 1, nh = h > 1 ? h / 2 : 1;
        for (int y = 0; y < nh; ++y) for (int x = 0; x < nw; ++x) {      // premultiplied alpha: plain box filter
            unsigned int acc[4] = {};
            for (int dy = 0; dy < 2; ++dy) for (int dx = 0; dx < 2; ++dx) {
                unsigned int p = buf[cur][(y * 2 + dy < h ? y * 2 + dy : h - 1) * w + (x * 2 + dx < w ? x * 2 + dx : w - 1)];
                for (int c = 0; c < 4; ++c) acc[c] += (p >> (c * 8)) & 0xFF;
            }
            unsigned int o = 0; for (int c = 0; c < 4; ++c) o |= ((acc[c] / 4) & 0xFF) << (c * 8);
            buf[cur ^ 1][y * nw + x] = o;
        }
        cur ^= 1; w = nw; h = nh;
    }
    RCVR_TextureFilled(dev, &g_ammoTex);
}
static void PutDV(HV3 p, float u, float v)
{
    if (g_ndv >= (int)(sizeof(g_dv) / sizeof(g_dv[0]))) return;
    TVtx& t = g_dv[g_ndv++]; t.x = p.x; t.y = p.y; t.z = p.z; t.c = 0xFFFFFFFFu; t.u = u; t.v = v;
}
// A charge bar's own u: its band runs from u 0.5 to 1 and the game slides it up to half a texture to the left as it
// drains. Kept a little inside the band (two texels at full size, enough for the smaller mipmaps too), an empty bar
// samples only the clear half: not a sliver of the band wrapped round from its far end, nor its first column.
static float BarU(float u) { return u < 0.51f ? 0.51f : u > 0.99f ? 0.99f : u; }

// ---- the DC-17m cell's painted gauge
// The third-person DC-17m models (the ones in your hand) have the cell's charge gauge painted on, and always full: the
// blaster's band of ticks round the back corner of its cell, the sniper's five lights. It showed through the counter's
// own gauge as that drained, so an empty cell still looked part-charged and a full one patchy. Now a dark plate covers
// the painted gauge, a little out from it. The blaster's draining gauge is laid over the plate in the painted gauge's own
// outline (the first-person panel's is a little smaller, and stands off the third-person cell). The sniper's lights stay
// the first-person panel's, in front of the plate. Model frame (exported axes, model units), from the third-person
// models (weapons.usx DC17mBlaster, DC17mSniper); each quad's corners, how far each also moves to meet the next quad
// at their shared edge, which way is out, and the gauge texture's v at each corner.
struct GaugeQuad { float p[4][3]; float ext[4][3]; float out[3]; float v[4]; };
static const GaugeQuad kBlasterGauge[2] = {
    { { { 7.973f,  5.091f, 6.936f }, { 7.973f, 13.948f, 6.936f }, { 7.165f, 13.886f, 6.935f }, { 7.165f,  5.092f, 6.935f } },
      { { 0, 0, 0 }, { 0, 0, 0 }, { -1, 0, 0 }, { -1, 0, 0 } }, { 0, 0, 1 }, { 0.127f, 0.127f, 0.166f, 0.166f } },   // the top
    { { { 7.165f,  5.092f, 6.935f }, { 7.165f, 13.886f, 6.935f }, { 7.165f, 13.926f, 5.101f }, { 7.165f,  5.120f, 5.101f } },
      { { 0, 0, 1 }, { 0, 0, 1 }, { 0, 0, 0 }, { 0, 0, 0 } }, { -1, 0, 0 }, { 0.166f, 0.166f, 0.248f, 0.248f } },   // the back
};
static const GaugeQuad kSniperGauge[1] = {
    { { { 7.778f, 5.124f, 6.398f }, { 7.747f, 10.108f, 6.461f }, { 7.721f, 10.108f, 4.310f }, { 7.709f, 5.084f, 4.313f } },
      { { 0, 0, 0 }, { 0, 0, 0 }, { 0, 0, 0 }, { 0, 0, 0 } }, { -1, 0, 0 }, { 0, 0, 0, 0 } },
};
static const float kGaugeY0 = 5.09f, kGaugeY1 = 13.95f;       // the blaster gauge's ends (u 0.99 at the first, 0.51 at the other)
static const float kPlateOut = 0.03f, kGaugeOut = 0.06f;      // model units out from the painted gauge
static const DWORD kPlateCol = 0xFF15181Bu;                     // the dark of an empty gauge
static Vtx g_pv[24];                                            // the plates (opaque, drawn before the counters)
static int g_npv = 0;
static void PutPlate(HV3 a, HV3 b, HV3 c)
{
    if (g_npv + 3 > (int)(sizeof(g_pv) / sizeof(g_pv[0]))) return;
    g_pv[g_npv++] = { a.x, a.y, a.z, kPlateCol }; g_pv[g_npv++] = { b.x, b.y, b.z, kPlateCol }; g_pv[g_npv++] = { c.x, c.y, c.z, kPlateCol };
}
// The game's own panels on the clone weapons (in the model's frame, like the grip hands), or a
// small panel of the same digits on top of any other gun.
static void BuildGunDisplay(const GunDisp& d, const float camR[3], const float camU[3])
{
    if (!(Art_Ready() & ART_DISPLAYS)) return;              // (its digits' texture is the game's too)
    if (d.kind >= 0 && d.kind < 4) {
        const GunDispMesh& m = g_art.gunDisp[d.kind];
        HV3 O = hv(d.o[0], d.o[1], d.o[2]), F = hv(d.F[0], d.F[1], d.F[2]), U = hv(d.U[0], d.U[1], d.U[2]);
        HV3 Rm = hmul(hv(d.R[0], d.R[1], d.R[2]), -1.0f);
        auto at = [&](const float* q) { return hadd(O, hmul(hadd(hadd(hmul(F, q[0]), hmul(Rm, q[1])), hmul(U, q[2])), d.k)); };
        bool plated = d.show[3] && (d.kind == 0 || d.kind == 1);       // a cell in the gun: its painted gauge covered
        for (int i = 0; i < m.n; ++i) {
            const DVert& v = m.v[i];
            int ch = v.ch & 3;
            if (!d.show[ch] || (ch == 3 && plated && d.kind == 0)) { i += 2 - (i % 3); continue; }   // whole triangle
            PutDV(at(v.p), (ch == 3 ? BarU(v.u) : v.u) + d.off[ch], v.v);
        }
        if (plated) {
            const GaugeQuad* g = d.kind == 0 ? kBlasterGauge : kSniperGauge;
            int nq = d.kind == 0 ? 2 : 1, layers = d.kind == 0 ? 2 : 1;
            for (int q = 0; q < nq; ++q)
                for (int layer = 0; layer < layers; ++layer) {
                    float out = layer ? kGaugeOut : kPlateOut;
                    HV3 c[4]; float u[4];
                    for (int i = 0; i < 4; ++i) {
                        float p[3];
                        for (int a = 0; a < 3; ++a) p[a] = g[q].p[i][a] + (g[q].out[a] + g[q].ext[i][a]) * out;
                        c[i] = at(p);
                        u[i] = BarU(0.99f - (g[q].p[i][1] - kGaugeY0) / (kGaugeY1 - kGaugeY0) * 0.48f) + d.off[3];
                    }
                    if (!layer) { PutPlate(c[0], c[1], c[2]); PutPlate(c[0], c[2], c[3]); continue; }
                    PutDV(c[0], u[0], g[q].v[0]); PutDV(c[1], u[1], g[q].v[1]); PutDV(c[2], u[2], g[q].v[2]);
                    PutDV(c[0], u[0], g[q].v[0]); PutDV(c[2], u[2], g[q].v[2]); PutDV(c[3], u[3], g[q].v[3]);
                }
        }
        return;
    }
    // any other gun: three digit cells (the blue clone digits) and the charge bar under them
    HV3 c = hv(d.c[0], d.c[1], d.c[2]), gx = hv(d.gx[0], d.gx[1], d.gx[2]), gy = hv(d.gy[0], d.gy[1], d.gy[2]);
    if (hdot(gx, hv(camR[0], camR[1], camR[2])) < 0) gx = hmul(gx, -1.0f);     // never mirrored, whichever way it's seen
    if (hdot(gy, hv(camU[0], camU[1], camU[2])) < 0) gy = hmul(gy, -1.0f);
    float hgt = d.cell, wid = d.cell * 1.1f;
    const float u0 = 0.903f, u1 = 0.992f, v0 = 0.376f, v1 = 0.496f;      // one framed digit cell
    for (int i = 0; i < 3; ++i) {
        if (!d.show[i]) continue;
        HV3 o = hadd(c, hmul(gx, (i - 1) * wid));
        HV3 a = hadd(hadd(o, hmul(gx, -0.5f * wid)), hmul(gy, 0.5f * hgt)), b = hadd(a, hmul(gx, wid));
        HV3 e = hadd(a, hmul(gy, -hgt)), f = hadd(b, hmul(gy, -hgt));
        float du = d.off[i];
        PutDV(a, u0 + du, v0); PutDV(b, u1 + du, v0); PutDV(f, u1 + du, v1);
        PutDV(a, u0 + du, v0); PutDV(f, u1 + du, v1); PutDV(e, u0 + du, v1);
    }
    if (d.show[3]) {
        HV3 o = hadd(c, hmul(gy, -0.5f * hgt - 0.22f * hgt));
        HV3 a = hadd(hadd(o, hmul(gx, -1.5f * wid)), hmul(gy, 0.15f * hgt)), b = hadd(a, hmul(gx, 3.0f * wid));
        HV3 e = hadd(a, hmul(gy, -0.3f * hgt)), f = hadd(b, hmul(gy, -0.3f * hgt));
        float du = d.off[3], ua = BarU(0.498f) + du, ub = BarU(1.0f) + du;
        PutDV(a, ua, 0.127f); PutDV(b, ub, 0.127f); PutDV(f, ub, 0.248f);
        PutDV(a, ua, 0.127f); PutDV(f, ub, 0.248f); PutDV(e, ua, 0.248f);
    }
}

// ---- every gun's own ammo display (motion.cpp Motion_GunCounters): opaque, as the game's are (its shader lights the
// digits by their own alpha and the rest of the texture only dimly; the DC-17m's texture is drawn as it is, black round them)
IDirect3DTexture9* GameTex_Lit(IDirect3DDevice9* dev, const char* pkg, const char* name, float ambient);   // gametex.cpp
bool GameTex_Failed(const char* name);
static TVtx        g_cv[2][48];
static int         g_ncv[2];
static const char* g_ctex[2];
bool Hands_CounterTexFailed(const char* texName) { return texName && GameTex_Failed(texName); }
static void BuildCounters(const CtrDraw* c, int n)
{
    g_ncv[0] = g_ncv[1] = 0;
    for (int k = 0; k < n && k < 2; ++k) {
        g_ctex[k] = c[k].texName;
        for (int i = 0; i + 2 < c[k].n && g_ncv[k] + 3 <= 48; i += 3)
            for (int j = 0; j < 3; ++j) {
                TVtx& t = g_cv[k][g_ncv[k]++];
                t.x = c[k].p[i + j][0]; t.y = c[k].p[i + j][1]; t.z = c[k].p[i + j][2]; t.c = 0xFFFFFFFFu;
                t.u = c[k].uv[i + j][0]; t.v = c[k].uv[i + j][1];
            }
    }
}
static IDirect3DTexture9* CounterTex(IDirect3DDevice9* dev, const char* texName)
{
    if (!texName) { EnsureAmmoTexture(dev); return g_ammoTex; }
    return GameTex_Lit(dev, "hudarmstextures", texName, 0.3f);          // (if not: RCVR's own panel from the next frame)
}
static void DrawCounters(IDirect3DDevice9* dev, bool inScene)
{
    bool any = false;
    for (int k = 0; k < 2; ++k) {
        if (g_ncv[k] < 3) continue;
        IDirect3DTexture9* tex = CounterTex(dev, g_ctex[k]);
        if (!tex) continue;
        if (!any) {
            any = true;
            dev->SetFVF(D3DFVF_XYZ | D3DFVF_DIFFUSE | D3DFVF_TEX1);
            dev->SetRenderState(D3DRS_SHADEMODE, D3DSHADE_GOURAUD);
            dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
            dev->SetRenderState(D3DRS_ZWRITEENABLE, inScene ? TRUE : FALSE);
            dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
            dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
            dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
            dev->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_DIFFUSE);
            dev->SetTextureStageState(0, D3DTSS_TEXCOORDINDEX, 0);
            dev->SetTextureStageState(0, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE);
            dev->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
            dev->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
            dev->SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_LINEAR);
            dev->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_WRAP);   // (the game's panners slide the digits round)
            dev->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
            dev->SetSamplerState(0, D3DSAMP_SRGBTEXTURE, FALSE);
        }
        dev->SetTexture(0, tex);
        dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, g_ncv[k] / 3, g_cv[k], sizeof(TVtx));
    }
    if (any) {
        dev->SetTexture(0, nullptr);
        static bool logged = false;
        if (!logged) { logged = true; Log("Ammo counter: the gun's own display drawn on it (%d triangles)", g_ncv[0] / 3); }
    }
}

// ---- power cells (physical reload): in the free hand, sliding into the well, falling, lying on the floor.
// The first-person DC-17m's own cell models, with the gun's texture, and their charge bar from the counter panel.
static IDirect3DTexture9* g_magTex = nullptr;
static IDirect3DDevice9*  g_magTexDev = nullptr;
static TVtx g_mv[24576];
static int  g_nmv = 0;
static void EnsureMagTexture(IDirect3DDevice9* dev)
{
    static IDirect3DDevice9* failedDev = nullptr;
    if (!(Art_Ready() & ART_CELLS)) return;
    if ((g_magTex && g_magTexDev == dev) || failedDev == dev) return;
    if (g_magTex) g_magTex->Release();
    g_magTex = nullptr; g_magTexDev = dev;
    int levels = 1; for (int s = kMagTexW; s > 1; s >>= 1) ++levels;
    if (FAILED(RCVR_MakeTexture(dev, kMagTexW, kMagTexH, levels, D3DFMT_A8R8G8B8, &g_magTex))) {
        g_magTex = nullptr; failedDev = dev; Log("Physical reload: could not create the power cell texture"); return;
    }
    static unsigned int buf[2][kMagTexW * kMagTexH];
    memcpy(buf[0], g_art.magTex, sizeof(unsigned int) * kMagTexW * kMagTexH);
    int w = kMagTexW, h = kMagTexH, cur = 0;
    for (int lv = 0; lv < levels; ++lv) {
        D3DLOCKED_RECT lr;
        if (SUCCEEDED(g_magTex->LockRect(lv, &lr, nullptr, 0))) {
            for (int y = 0; y < h; ++y) memcpy((uint8_t*)lr.pBits + y * lr.Pitch, &buf[cur][y * w], w * 4);
            g_magTex->UnlockRect(lv);
        }
        if (w == 1 && h == 1) break;
        int nw = w > 1 ? w / 2 : 1, nh = h > 1 ? h / 2 : 1;
        for (int y = 0; y < nh; ++y) for (int x = 0; x < nw; ++x) {
            unsigned int acc[4] = {};
            for (int dy = 0; dy < 2; ++dy) for (int dx = 0; dx < 2; ++dx) {
                unsigned int p = buf[cur][(y * 2 + dy < h ? y * 2 + dy : h - 1) * w + (x * 2 + dx < w ? x * 2 + dx : w - 1)];
                for (int c = 0; c < 4; ++c) acc[c] += (p >> (c * 8)) & 0xFF;
            }
            unsigned int o = 0; for (int c = 0; c < 4; ++c) o |= ((acc[c] / 4) & 0xFF) << (c * 8);
            buf[cur ^ 1][y * nw + x] = o;
        }
        cur ^= 1; w = nw; h = nh;
    }
    RCVR_TextureFilled(dev, &g_magTex);
}
// The anti-armour round: the game's own model and texture, smooth-shaded.
static IDirect3DTexture9* g_roundTex = nullptr;
static IDirect3DDevice9*  g_roundTexDev = nullptr;
static TVtx g_rv[16384];
static int  g_nrv = 0;
static void EnsureTexture(IDirect3DDevice9* dev, IDirect3DTexture9*& tex, IDirect3DDevice9*& texDev, const unsigned int* src, int W, int H, const char* what)
{
    static IDirect3DDevice9* failedDev[4]; static const char* failedWhat[4]; static int nFailed = 0;
    if (tex && texDev == dev) return;
    for (int i = 0; i < nFailed; ++i) if (failedDev[i] == dev && failedWhat[i] == what) return;
    if (tex) tex->Release();
    tex = nullptr; texDev = dev;
    int levels = 1; for (int s = W > H ? W : H; s > 1; s >>= 1) ++levels;
    if (FAILED(RCVR_MakeTexture(dev, W, H, levels, D3DFMT_A8R8G8B8, &tex))) {
        tex = nullptr; if (nFailed < 4) { failedDev[nFailed] = dev; failedWhat[nFailed] = what; ++nFailed; }
        Log("Could not create the %s texture", what); return;
    }
    static unsigned int buf[2][256 * 256];
    if (W * H > 256 * 256) { tex->Release(); tex = nullptr; return; }
    memcpy(buf[0], src, sizeof(unsigned int) * W * H);
    int w = W, h = H, cur = 0;
    for (int lv = 0; lv < levels; ++lv) {
        D3DLOCKED_RECT lr;
        if (SUCCEEDED(tex->LockRect(lv, &lr, nullptr, 0))) {
            for (int y = 0; y < h; ++y) memcpy((uint8_t*)lr.pBits + y * lr.Pitch, &buf[cur][y * w], w * 4);
            tex->UnlockRect(lv);
        }
        if (w == 1 && h == 1) break;
        int nw = w > 1 ? w / 2 : 1, nh = h > 1 ? h / 2 : 1;
        for (int y = 0; y < nh; ++y) for (int x = 0; x < nw; ++x) {
            unsigned int acc[4] = {};
            for (int dy = 0; dy < 2; ++dy) for (int dx = 0; dx < 2; ++dx) {
                unsigned int p = buf[cur][(y * 2 + dy < h ? y * 2 + dy : h - 1) * w + (x * 2 + dx < w ? x * 2 + dx : w - 1)];
                for (int c = 0; c < 4; ++c) acc[c] += (p >> (c * 8)) & 0xFF;
            }
            unsigned int o = 0; for (int c = 0; c < 4; ++c) o |= ((acc[c] / 4) & 0xFF) << (c * 8);
            buf[cur ^ 1][y * nw + x] = o;
        }
        cur ^= 1; w = nw; h = nh;
    }
    RCVR_TextureFilled(dev, &tex);
}
static void BuildRound(const MagDraw& m)
{
    HV3 O = hv(m.o[0], m.o[1], m.o[2]), F = hv(m.F[0], m.F[1], m.F[2]), U = hv(m.U[0], m.U[1], m.U[2]);
    HV3 Rm = hmul(hv(m.R[0], m.R[1], m.R[2]), -1.0f);       // the model's (mirrored) y
    if (!(Art_Ready() & ART_ROUND)) return;
    int n = g_art.roundVertCount;
    if (n <= 0 || g_nrv + n > (int)(sizeof(g_rv) / sizeof(g_rv[0]))) return;
    for (int i = 0; i < n; ++i) {
        const RoundVert& v = g_art.roundVert[i];
        HV3 p = hadd(O, hmul(hadd(hadd(hmul(F, v.p[0]), hmul(Rm, v.p[1])), hmul(U, v.p[2])), m.k));
        HV3 n = hnorm(hadd(hadd(hmul(F, v.n[0]), hmul(Rm, v.n[1])), hmul(U, v.n[2])));
        TVtx& t = g_rv[g_nrv++]; t.x = p.x; t.y = p.y; t.z = p.z; t.c = ShadeGrey(n); t.u = v.u; t.v = v.v;
    }
}
// The Trandoshan guns' magazines (kinds 3 on): the first-person model's own magazine, each with its own texture.
static const int kMaxTrMag = 4;
static IDirect3DTexture9* g_trTex[kMaxTrMag];
static IDirect3DDevice9*  g_trTexDev[kMaxTrMag];
static TVtx g_tmv[kMaxTrMag][4608];
static int  g_ntmv[kMaxTrMag];
static void BuildTrMag(const MagDraw& m)
{
    int i = m.kind - 3;
    if (i < 0 || i >= kNumTrMagMesh || i >= kMaxTrMag || !(Art_Ready() & ART_TRMAGS)) return;
    const TrMagMesh& mm = g_art.trMag[i];
    if (g_ntmv[i] + mm.n > (int)(sizeof(g_tmv[0]) / sizeof(g_tmv[0][0]))) return;   // whole magazines only
    HV3 O = hv(m.o[0], m.o[1], m.o[2]), F = hv(m.F[0], m.F[1], m.F[2]), U = hv(m.U[0], m.U[1], m.U[2]);
    HV3 Rm = hmul(hv(m.R[0], m.R[1], m.R[2]), -1.0f);       // the model's (mirrored) y is the gun's left
    for (int v = 0; v < mm.n; ++v) {
        const MagVert& mv = mm.v[v];
        HV3 p = hadd(O, hmul(hadd(hadd(hmul(F, mv.p[0]), hmul(Rm, mv.p[1])), hmul(U, mv.p[2])), m.k));
        HV3 n = hnorm(hadd(hadd(hmul(F, mv.n[0]), hmul(Rm, mv.n[1])), hmul(U, mv.n[2])));
        TVtx& t = g_tmv[i][g_ntmv[i]++]; t.x = p.x; t.y = p.y; t.z = p.z; t.c = ShadeGrey(n); t.u = mv.u; t.v = mv.v;
    }
}
static void BuildCell(const MagDraw& m)
{
    if (m.kind == 2) { BuildRound(m); return; }
    if (m.kind >= 3) { BuildTrMag(m); return; }
    int kind = m.kind & 1;
    if (!(Art_Ready() & ART_CELLS)) return;
    const MagMesh& mm = g_art.magMesh[kind];
    HV3 O = hv(m.o[0], m.o[1], m.o[2]), F = hv(m.F[0], m.F[1], m.F[2]), U = hv(m.U[0], m.U[1], m.U[2]);
    HV3 Rm = hmul(hv(m.R[0], m.R[1], m.R[2]), -1.0f);       // the model's (mirrored) y is the gun's left
    if (g_nmv + mm.n > (int)(sizeof(g_mv) / sizeof(g_mv[0]))) return;   // whole cells only
    for (int i = 0; i < mm.n; ++i) {
        const MagVert& v = mm.v[i];
        HV3 p = hadd(O, hmul(hadd(hadd(hmul(F, v.p[0]), hmul(Rm, v.p[1])), hmul(U, v.p[2])), m.k));
        HV3 n = hnorm(hadd(hadd(hmul(F, v.n[0]), hmul(Rm, v.n[1])), hmul(U, v.n[2])));
        TVtx& t = g_mv[g_nmv++]; t.x = p.x; t.y = p.y; t.z = p.z; t.c = ShadeGrey(n); t.u = v.u; t.v = v.v;
    }
    // its charge bar (the counter panel's bar lives on the cell)
    if (!(Art_Ready() & ART_DISPLAYS)) return;
    const GunDispMesh& dm = g_art.gunDisp[kind];
    float off = -0.5f * (1.0f - (m.fill < 0 ? 0 : m.fill > 1 ? 1 : m.fill));
    for (int i = 0; i + 2 < dm.n; i += 3) {
        if ((dm.v[i].ch & 3) != 3) continue;                    // whole triangles of the bar
        for (int j = 0; j < 3; ++j) {
            const DVert& v = dm.v[i + j];
            float lp[3] = { v.p[0] - mm.bone[0], v.p[1] - mm.bone[1], v.p[2] - mm.bone[2] };
            HV3 p = hadd(O, hmul(hadd(hadd(hmul(F, lp[0]), hmul(Rm, lp[1])), hmul(U, lp[2])), m.k));
            PutDV(p, BarU(v.u) + off, v.v);
        }
    }
}

// ---- muzzle flashes (dual pistols): a blue-white glow at each barrel for a moment after it fires
static IDirect3DTexture9* g_flashTex = nullptr;
static IDirect3DDevice9*  g_flashTexDev = nullptr;
static TVtx g_fv[48];
static int  g_nfv = 0;
static void EnsureFlashTexture(IDirect3DDevice9* dev)
{
    if (g_flashTex && g_flashTexDev == dev) return;
    if (g_flashTex) g_flashTex->Release();
    g_flashTex = nullptr; g_flashTexDev = dev;
    const int S = 64;
    if (FAILED(RCVR_MakeTexture(dev, S, S, 1, D3DFMT_A8R8G8B8, &g_flashTex))) { g_flashTex = nullptr; return; }
    D3DLOCKED_RECT lr;
    if (SUCCEEDED(g_flashTex->LockRect(0, &lr, nullptr, 0))) {
        for (int y = 0; y < S; ++y) for (int x = 0; x < S; ++x) {
            float dx = (x + 0.5f) / S * 2 - 1, dy = (y + 0.5f) / S * 2 - 1;
            float r = sqrtf(dx * dx + dy * dy);
            float a = r >= 1 ? 0.0f : (1 - r) * (1 - r);                          // soft glow
            float spike = (fabsf(dx) < 0.06f || fabsf(dy) < 0.06f) ? (1 - r) * 0.8f : 0.0f;   // four short rays
            float v = a + (spike > 0 ? spike : 0); if (v > 1) v = 1;
            DWORD b = (DWORD)(v * 255.0f);
            ((DWORD*)((uint8_t*)lr.pBits + y * lr.Pitch))[x] = (b << 24) | (b << 16) | (b << 8) | b;
        }
        g_flashTex->UnlockRect(0);
    }
    RCVR_TextureFilled(dev, &g_flashTex);
}
static void BuildFlash(const float pos[3], float age, const float camR[3], const float camU[3])
{
    const float life = 0.07f;
    if (!(age >= 0.0f && age < life) || g_nfv + 6 > (int)(sizeof(g_fv) / sizeof(g_fv[0]))) return;
    float k = 1.0f - age / life;
    float sz = (0.035f + 0.02f * k) * g_cfg.worldScale;
    HV3 c = hv(pos[0], pos[1], pos[2]), r = hmul(hv(camR[0], camR[1], camR[2]), sz), u = hmul(hv(camU[0], camU[1], camU[2]), sz);
    DWORD a = (DWORD)(255 * k);
    DWORD col = 0xFF000000u | ((a * 150 / 255) << 16) | ((a * 210 / 255) << 8) | a;   // DC-15 blue-white
    HV3 p0 = hsub(hsub(c, r), u), p1 = hsub(hadd(c, r), u), p2 = hadd(hadd(c, r), u), p3 = hadd(hsub(c, r), u);
    TVtx q[6] = { { p0.x, p0.y, p0.z, col, 0, 1 }, { p1.x, p1.y, p1.z, col, 1, 1 }, { p2.x, p2.y, p2.z, col, 1, 0 },
                  { p0.x, p0.y, p0.z, col, 0, 1 }, { p2.x, p2.y, p2.z, col, 1, 0 }, { p3.x, p3.y, p3.z, col, 0, 0 } };
    for (int i = 0; i < 6; ++i) g_fv[g_nfv++] = q[i];
}

// ---- rendering
void Hands_Draw(IDirect3DDevice9* dev, int eye, bool inScene)
{
    eye &= 1;
    if (!dev || g_drawn[eye]) return;
    HandFrame hands[2];
    bool bodyHands = UE2_BodyHand(0) > 0.0f || UE2_BodyHand(1) > 0.0f;   // (the full body's own hands: their knives)
    Motion_GetHands(hands, bodyHands);
    GunDisp disp[2] = {};
    int nDisp = inScene ? Motion_GunDisplays(disp) : 0;
    static CtrDraw ctr[2];
    int nCtr = inScene ? Motion_GunCounters(ctr, 2) : 0;
    float flashPos[2][3], flashAge[2];
    int nFlash = inScene ? Motion_MuzzleFlashes(flashPos, flashAge) : 0;
    MagDraw mags[24];                                       // (a shotgun's window has 8 shells)
    int nMag = inScene ? Motion_MagDraws(mags, 24) : 0;
    bool lens = Scope_HaveImage();                          // sniper scope: its view on the eyepiece
    if (!hands[0].valid && !hands[1].valid && !nDisp && !nCtr && !nFlash && !nMag && !lens) return;

    float C[3], F[3], R[3], U[3];
    if (!VR_EyeCamera(eye, C, F, R, U)) return;
    D3DMATRIX proj;
    if (!VR_WorldProjection(proj)) return;
    g_drawn[eye] = true;

    // light from above and slightly behind the viewer, in world space
    W_light = hnorm(hadd(hadd(hmul(hv(U[0], U[1], U[2]), 0.85f), hmul(hv(F[0], F[1], F[2]), -0.35f)), hmul(hv(R[0], R[1], R[2]), 0.25f)));

    g_nv = 0; g_ntv = 0; g_ndv = 0; g_npv = 0;
    int art = Art_Ready();
    bool commando = g_cfg.commandoGloves && (art & ART_GLOVE);   // (until the game's glove is read: the plain one)
    for (int i = 0; i < 2; ++i) {
        if (!hands[i].valid) continue;
        bool bodyGrip = false;
        float bs = UE2_BodyHand(hands[i].left ? 0 : 1, &bodyGrip);
        if (bs > 0.0f) {                                    // the full body's own hand is there: no glove - only the knife
            if (commando && !bodyGrip) BuildKnife(hands[i], bs, -1.7f);
            continue;
        }
        if (!g_cfg.hands) continue;                         // (fetched for the body's own hands' knives)
        float fs = UE2_BodyHandSize(hands[i].left ? 0 : 1);
        if (fs > 0.0f) hands[i].scale = fs * kHandLen / 0.19f;  // (standing in for the body's hand: at its size)
        if (!commando) BuildHand(hands[i]);
        else if (hands[i].gun && g_cfg.gunGripHand && GripMade(hands[i].gunKind)) BuildGripHand(hands[i]);
        else BuildCommandoHand(hands[i]);
    }
    for (int k = 0; k < nDisp; ++k) BuildGunDisplay(disp[k], R, U);
    BuildCounters(ctr, nCtr);
    g_nmv = 0; g_nrv = 0;
    for (int k = 0; k < kMaxTrMag; ++k) g_ntmv[k] = 0;
    for (int k = 0; k < nMag; ++k) BuildCell(mags[k]);
    int ntm = 0; for (int k = 0; k < kMaxTrMag; ++k) ntm += g_ntmv[k];
    g_nfv = 0;
    for (int k = 0; k < nFlash; ++k) BuildFlash(flashPos[k], flashAge[k], R, U);
    if (g_nv < 3 && g_ntv < 3 && g_ndv < 3 && g_ncv[0] < 3 && g_ncv[1] < 3 && g_nfv < 3 && g_nmv < 3 && g_nrv < 3 && ntm < 3 && !lens) return;
    if (g_nmv >= 3) EnsureMagTexture(dev);
    for (int k = 0; k < kMaxTrMag && k < kNumTrMagMesh; ++k)
        if (g_ntmv[k] >= 3) EnsureTexture(dev, g_trTex[k], g_trTexDev[k], g_art.trMag[k].tex, g_art.trMag[k].tw, g_art.trMag[k].th, "Trandoshan magazine");
    if (g_nrv >= 3) EnsureTexture(dev, g_roundTex, g_roundTexDev, g_art.roundTex, kRoundTexW, kRoundTexH, "anti-armour round");
    if (commando) EnsureGloveTexture(dev);
    if (g_ndv >= 3) EnsureAmmoTexture(dev);
    if (g_nfv >= 3) EnsureFlashTexture(dev);

    // view matrix from the eye camera (row-vector convention: v' = v * M)
    D3DMATRIX view = {};
    view._11 = R[0]; view._12 = U[0]; view._13 = F[0];
    view._21 = R[1]; view._22 = U[1]; view._23 = F[1];
    view._31 = R[2]; view._32 = U[2]; view._33 = F[2];
    view._41 = -(C[0] * R[0] + C[1] * R[1] + C[2] * R[2]);
    view._42 = -(C[0] * U[0] + C[1] * U[1] + C[2] * U[2]);
    view._43 = -(C[0] * F[0] + C[1] * F[1] + C[2] * F[2]);
    view._44 = 1.0f;
    D3DMATRIX ident = {}; ident._11 = ident._22 = ident._33 = ident._44 = 1.0f;

    IDirect3DStateBlock9* sb = nullptr;
    if (FAILED(dev->CreateStateBlock(D3DSBT_ALL, &sb))) return;
    sb->Capture();

    IDirect3DSurface9* bb = nullptr; IDirect3DSurface9* oldRT = nullptr;
    if (!inScene) {
        dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb);
        dev->GetRenderTarget(0, &oldRT);
        if (bb) {
            dev->SetRenderTarget(0, bb);
            D3DSURFACE_DESC bd; bb->GetDesc(&bd);
            D3DVIEWPORT9 vp = { 0, 0, bd.Width, bd.Height, 0.0f, 1.0f };
            dev->SetViewport(&vp);
        }
    }
    bool began = !inScene && SUCCEEDED(dev->BeginScene());
    if (inScene || began) {
        dev->SetTransform(D3DTS_WORLD, &ident);
        dev->SetTransform(D3DTS_VIEW, &view);
        dev->SetTransform(D3DTS_PROJECTION, &proj);
        dev->SetVertexShader(nullptr); dev->SetPixelShader(nullptr);
        dev->SetFVF(D3DFVF_XYZ | D3DFVF_DIFFUSE);
        dev->SetTexture(0, nullptr); dev->SetTexture(1, nullptr);
        dev->SetRenderState(D3DRS_LIGHTING, FALSE);
        dev->SetRenderState(D3DRS_FOGENABLE, FALSE);
        dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
        dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
        dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
        dev->SetRenderState(D3DRS_STENCILENABLE, FALSE);
        dev->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
        dev->SetRenderState(D3DRS_CLIPPLANEENABLE, 0);
        dev->SetRenderState(D3DRS_COLORWRITEENABLE, 0xF);
        dev->SetRenderState(D3DRS_SHADEMODE, D3DSHADE_FLAT);
        if (inScene) {
            DWORD z = 0; dev->GetRenderState(D3DRS_ZENABLE, &z);
            if (z == D3DZB_FALSE) dev->SetRenderState(D3DRS_ZENABLE, D3DZB_TRUE);   // keep the game's mode (z or w buffer)
            dev->SetRenderState(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
            dev->SetRenderState(D3DRS_ZWRITEENABLE, TRUE);
        } else {
            dev->SetRenderState(D3DRS_ZENABLE, D3DZB_FALSE);                         // depth unknown here: draw on top
        }
        dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
        dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_DIFFUSE);
        dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
        dev->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_DIFFUSE);
        dev->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
        dev->SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
        if (g_nv >= 3) dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, g_nv / 3, g_v, sizeof(Vtx));
        if (g_ntv >= 3) {
            dev->SetFVF(D3DFVF_XYZ | D3DFVF_DIFFUSE | D3DFVF_TEX1);
            dev->SetRenderState(D3DRS_SHADEMODE, D3DSHADE_GOURAUD);
            dev->SetTexture(0, g_gloveTex);
            dev->SetTextureStageState(0, D3DTSS_COLOROP, g_gloveTex ? D3DTOP_MODULATE : D3DTOP_SELECTARG2);
            dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
            dev->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
            dev->SetTextureStageState(0, D3DTSS_TEXCOORDINDEX, 0);
            dev->SetTextureStageState(0, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE);
            dev->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
            dev->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
            dev->SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_LINEAR);
            dev->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_WRAP);
            dev->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_WRAP);
            dev->SetSamplerState(0, D3DSAMP_SRGBTEXTURE, FALSE);
            dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, g_ntv / 3, g_tv, sizeof(TVtx));
            dev->SetTexture(0, nullptr);
        }
        if (g_nmv >= 3) {
            // power cells: the gun's texture, lit like the gloves
            dev->SetFVF(D3DFVF_XYZ | D3DFVF_DIFFUSE | D3DFVF_TEX1);
            dev->SetRenderState(D3DRS_SHADEMODE, D3DSHADE_GOURAUD);
            dev->SetTexture(0, g_magTex);
            dev->SetTextureStageState(0, D3DTSS_COLOROP, g_magTex ? D3DTOP_MODULATE : D3DTOP_SELECTARG2);
            dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
            dev->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
            dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
            dev->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_DIFFUSE);
            dev->SetTextureStageState(0, D3DTSS_TEXCOORDINDEX, 0);
            dev->SetTextureStageState(0, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE);
            dev->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
            dev->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
            dev->SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_LINEAR);
            dev->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_WRAP);
            dev->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_WRAP);
            dev->SetSamplerState(0, D3DSAMP_SRGBTEXTURE, FALSE);
            dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, g_nmv / 3, g_mv, sizeof(TVtx));
            dev->SetTexture(0, nullptr);
            static bool loggedM = false;
            if (!loggedM) { loggedM = true; Log("Physical reload: power cell drawn (%d triangles)", g_nmv / 3); }
        }
        if (ntm >= 3) {
            // Trandoshan magazines: each gun's own texture, lit like the gloves
            dev->SetFVF(D3DFVF_XYZ | D3DFVF_DIFFUSE | D3DFVF_TEX1);
            dev->SetRenderState(D3DRS_SHADEMODE, D3DSHADE_GOURAUD);
            dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
            dev->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
            dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
            dev->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_DIFFUSE);
            dev->SetTextureStageState(0, D3DTSS_TEXCOORDINDEX, 0);
            dev->SetTextureStageState(0, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE);
            dev->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
            dev->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
            dev->SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_LINEAR);
            dev->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);   // an atlas: no wrapping into the next part
            dev->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
            dev->SetSamplerState(0, D3DSAMP_SRGBTEXTURE, FALSE);
            for (int k = 0; k < kMaxTrMag && k < kNumTrMagMesh; ++k) {
                if (g_ntmv[k] < 3) continue;
                dev->SetTexture(0, g_trTex[k]);
                dev->SetTextureStageState(0, D3DTSS_COLOROP, g_trTex[k] ? D3DTOP_MODULATE : D3DTOP_SELECTARG2);
                dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, g_ntmv[k] / 3, g_tmv[k], sizeof(TVtx));
                static bool loggedT[kMaxTrMag];
                if (!loggedT[k]) { loggedT[k] = true; Log("Physical reload: Trandoshan magazine %d drawn (%d triangles)", k, g_ntmv[k] / 3); }
            }
            dev->SetTexture(0, nullptr);
        }
        if (g_nrv >= 3) {
            // anti-armour rounds: their own texture, lit like the gloves
            dev->SetFVF(D3DFVF_XYZ | D3DFVF_DIFFUSE | D3DFVF_TEX1);
            dev->SetRenderState(D3DRS_SHADEMODE, D3DSHADE_GOURAUD);
            dev->SetTexture(0, g_roundTex);
            dev->SetTextureStageState(0, D3DTSS_COLOROP, g_roundTex ? D3DTOP_MODULATE : D3DTOP_SELECTARG2);
            dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
            dev->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
            dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
            dev->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_DIFFUSE);
            dev->SetTextureStageState(0, D3DTSS_TEXCOORDINDEX, 0);
            dev->SetTextureStageState(0, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE);
            dev->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
            dev->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
            dev->SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_LINEAR);
            dev->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_WRAP);
            dev->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_WRAP);
            dev->SetSamplerState(0, D3DSAMP_SRGBTEXTURE, FALSE);
            dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, g_nrv / 3, g_rv, sizeof(TVtx));
            dev->SetTexture(0, nullptr);
            static bool loggedR = false;
            if (!loggedR) { loggedR = true; Log("Physical reload: anti-armour round drawn (%d triangles)", g_nrv / 3); }
        }
        if (lens) {
            // the sniper scope's view on its eyepiece (depth-tested against the gun, like the gloves)
            Scope_DrawLens(dev, C);
            dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
            dev->SetRenderState(D3DRS_ZWRITEENABLE, inScene ? TRUE : FALSE);
            dev->SetTexture(0, nullptr);
        }
        if (g_npv >= 3 && g_ndv >= 3 && g_ammoTex) {
            // the plates over the DC-17m cell's painted gauge: opaque, depth-tested and written, under the counter
            dev->SetFVF(D3DFVF_XYZ | D3DFVF_DIFFUSE);
            dev->SetRenderState(D3DRS_SHADEMODE, D3DSHADE_FLAT);
            dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
            dev->SetRenderState(D3DRS_ZWRITEENABLE, inScene ? TRUE : FALSE);
            dev->SetTexture(0, nullptr);
            dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
            dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_DIFFUSE);
            dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
            dev->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_DIFFUSE);
            dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, g_npv / 3, g_pv, sizeof(Vtx));
            static bool loggedP = false;
            if (!loggedP) { loggedP = true; Log("Ammo counter: the cell's painted gauge covered - the gauge on it drains to dark"); }
        }
        if (g_ndv >= 3 && g_ammoTex) {
            // the counter glows like the game's display: premultiplied alpha over the gun, depth-tested, no depth write
            dev->SetFVF(D3DFVF_XYZ | D3DFVF_DIFFUSE | D3DFVF_TEX1);
            dev->SetRenderState(D3DRS_SHADEMODE, D3DSHADE_GOURAUD);
            dev->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
            dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
            dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_ONE);
            dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
            dev->SetRenderState(D3DRS_BLENDOP, D3DBLENDOP_ADD);
            dev->SetTexture(0, g_ammoTex);
            dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
            dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
            dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
            dev->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
            dev->SetTextureStageState(0, D3DTSS_TEXCOORDINDEX, 0);
            dev->SetTextureStageState(0, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE);
            dev->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
            dev->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
            dev->SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_LINEAR);
            dev->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_WRAP);
            dev->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_WRAP);
            dev->SetSamplerState(0, D3DSAMP_SRGBTEXTURE, FALSE);
            dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, g_ndv / 3, g_dv, sizeof(TVtx));
            dev->SetTexture(0, nullptr);
            static bool loggedD = false;
            if (!loggedD) { loggedD = true; Log("Ammo counter drawn on the gun (%d triangles, %s)", g_ndv / 3,
                                                disp[0].kind < 4 ? "the game's own panels" : "panel on top of the gun"); }
        }
        DrawCounters(dev, inScene);                                // every gun's own display (opaque, before the flashes)
        if (g_nfv >= 3 && g_flashTex) {
            // muzzle flashes: additive glow, depth-tested so a hand or wall in front hides them
            dev->SetFVF(D3DFVF_XYZ | D3DFVF_DIFFUSE | D3DFVF_TEX1);
            dev->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
            dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
            dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_ONE);
            dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_ONE);
            dev->SetRenderState(D3DRS_BLENDOP, D3DBLENDOP_ADD);
            dev->SetTexture(0, g_flashTex);
            dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE);
            dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
            dev->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
            dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
            dev->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
            dev->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
            dev->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
            dev->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
            dev->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
            dev->SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
            dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, g_nfv / 3, g_fv, sizeof(TVtx));
            dev->SetTexture(0, nullptr);
        }
        if (began) dev->EndScene();
    }
    if (!inScene) {
        dev->SetRenderTarget(0, oldRT ? oldRT : bb);
        if (oldRT) oldRT->Release();
        if (bb) bb->Release();
    }
    sb->Apply();
    sb->Release();

    static bool logged = false;
    if (!logged) { logged = true; Log("Gloves drawn (%d triangles, %s%s, %s)", (g_nv + g_ntv) / 3, inScene ? "depth-tested in the scene" : "overlay",
                                      g_ntv ? ", the game's commando gloves" : "",
                                      commando ? "commando game model" : "plain VR gloves"); }
}
