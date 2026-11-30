// RCVR - checks src/art.cpp: reads the game's packages as the DLL does and compares everything it makes with a
// reference copy of what RCVR used to carry (never shipped; its folder is given on the command line).
//   g++ -O2 -std=c++17 -I src -I <ref> tools/arttest.cpp src/art.cpp -o arttest && ./arttest <GameData folder> [parts dump]
// (the parts dump: each gun part's points and box, for checking how main.cpp sorts the models' pieces with them)
#include "art.h"
#include <stdio.h>
#include <stdarg.h>
#include <math.h>
#include <string.h>
#include <vector>
#include <string>

namespace ref {
#include "hands_data.h"
#include "gundisp_data.h"
#include "mag_data.h"
#include "round_data.h"
#include "scope_data.h"
#include "trmag_data.h"
#include "bodyhand_data.h"
#include "module_data.h"
#include "counter_data_v135.h"         // (the counters as v135 had them: the repeater's built in)
}

static void TestLog(const char* fmt, ...) { va_list ap; va_start(ap, fmt); printf("  [log] "); vprintf(fmt, ap); printf("\n"); va_end(ap); }
static int g_fail = 0;
static void Check(bool ok, const char* what, const char* fmt, ...)
{
    va_list ap; va_start(ap, fmt);
    printf("%s %-34s ", ok ? "ok  " : "FAIL", what); vprintf(fmt, ap); printf("\n");
    va_end(ap);
    if (!ok) ++g_fail;
}

// ---- textures: pixel for pixel
static void Tex(const char* what, const unsigned int* a, const unsigned int* b, int n, int tol = 0, int allowBad = 0)
{
    int bad = 0, worst = 0;
    for (int i = 0; i < n; ++i) {
        if (a[i] == b[i]) continue;
        int d = 0;
        for (int c = 0; c < 4; ++c) { int x = (int)((a[i] >> (c * 8)) & 255) - (int)((b[i] >> (c * 8)) & 255); if (x < 0) x = -x; if (x > d) d = x; }
        if (d > worst) worst = d;
        ++bad;
    }
    Check(worst <= tol && bad <= allowBad, what, "pixels differing %d of %d, largest difference %d", bad, n, worst);
}

// ---- triangle sets (the order of triangles and vertices doesn't change a drawing): each of ours to one of theirs
// with the same texture coordinates (turned round its corners, the same way round) and nearly the same places
struct Corner { float p[3], n[3], u, v; int ch; float w[3]; int b[3]; };
struct Tri { Corner c[3]; };
struct Stats { int matched = 0, total = 0, theirs = 0; double pos = 0, nrm = 0, uv = 0, w = 0; int nrmBad = 0, boneBad = 0, chBad = 0; };
static Stats Match(const std::vector<Tri>& ours, const std::vector<Tri>& theirs, double posTol, double nrmTol)
{
    Stats s; s.total = (int)ours.size(); s.theirs = (int)theirs.size();
    std::vector<bool> used(theirs.size(), false);
    for (const Tri& a : ours) {
        int best = -1, bestRot = 0; double bestErr = 1e9;
        for (size_t j = 0; j < theirs.size(); ++j) {
            if (used[j]) continue;
            for (int rot = 0; rot < 3; ++rot) {
                double e = 0, eu = 0;
                for (int k = 0; k < 3; ++k) {
                    const Corner &x = a.c[k], &y = theirs[j].c[(k + rot) % 3];
                    for (int d = 0; d < 3; ++d) e = fmax(e, fabs(x.p[d] - y.p[d]));
                    eu = fmax(eu, fmax(fabs(x.u - y.u), fabs(x.v - y.v)));
                }
                if (eu < 2e-4 && e < posTol && e < bestErr) { bestErr = e; best = (int)j; bestRot = rot; }
            }
        }
        if (best < 0) continue;
        used[best] = true; ++s.matched;
        for (int k = 0; k < 3; ++k) {
            const Corner &x = a.c[k], &y = theirs[best].c[(k + bestRot) % 3];
            double en = 0;
            for (int d = 0; d < 3; ++d) { s.pos = fmax(s.pos, fabs(x.p[d] - y.p[d])); en = fmax(en, fabs(x.n[d] - y.n[d])); s.w = fmax(s.w, fabs(x.w[d] - y.w[d])); }
            s.nrm = fmax(s.nrm, en); if (en > nrmTol) ++s.nrmBad;
            s.uv = fmax(s.uv, fmax(fabs(x.u - y.u), fabs(x.v - y.v)));
            for (int d = 0; d < 3; ++d) if (x.w[d] > 0 && x.b[d] != y.b[d]) ++s.boneBad;
            if (x.ch != y.ch) ++s.chBad;
        }
    }
    return s;
}
template <class V> static Corner C(const V& v) { Corner c = {}; memcpy(c.p, v.p, sizeof(c.p)); memcpy(c.n, v.n, sizeof(c.n)); c.u = v.u; c.v = v.v; return c; }
static Corner CD(const float* p, float u, float v, int ch) { Corner c = {}; memcpy(c.p, p, 12); c.u = u; c.v = v; c.ch = ch; return c; }
template <class V> static std::vector<Tri> Indexed(const V* v, const unsigned short* idx, int ni)
{
    std::vector<Tri> t(ni / 3);
    for (int i = 0; i < ni; ++i) t[i / 3].c[i % 3] = C(v[idx[i]]);
    return t;
}
template <class V> static std::vector<Tri> List(const V* v, int n)
{
    std::vector<Tri> t(n / 3);
    for (int i = 0; i < n; ++i) t[i / 3].c[i % 3] = C(v[i]);
    return t;
}
static void Report(const char* what, const Stats& s, double posTol, double nrmTol, int nrmBadAllowed = 0)
{
    bool ok = s.matched == s.total && s.total == s.theirs && s.pos <= posTol && s.nrmBad <= nrmBadAllowed && s.boneBad == 0 && s.chBad == 0;
    Check(ok, what, "triangles %d/%d (theirs %d), largest place difference %.5f, normal %.5f (%d corners over %.3f), uv %.6f, weight %.5f%s%s",
          s.matched, s.total, s.theirs, s.pos, s.nrm, s.nrmBad, nrmTol, s.uv, s.w, s.boneBad ? " BONES DIFFER" : "", s.chBad ? " CHANNELS DIFFER" : "");
}

int main(int argc, char** argv)
{
    if (argc < 2) { printf("usage: arttest <GameData folder>\n"); return 2; }
    static Art art;
    int got = Art_Load(argv[1], art, TestLog);
    printf("pieces made: 0x%02X (all: 0x%02X)\n", got, ART_ALL);
    Check(got == ART_ALL, "every piece", "0x%02X", got);

    if (got & ART_GLOVE) {
        Tex("glove texture", art.handTex, ref::kHandTex, kHandTexW * kHandTexH);
        double bd = 0; int pd = 0;
        for (int i = 0; i < kHandBones; ++i) {
            const HBone &a = art.handBone[i]; const ref::HBone& b = ref::kHandBone[i];
            if (a.parent != b.parent || a.group != b.group) ++pd;
            for (int k = 0; k < 3; ++k) { bd = fmax(bd, fabs(a.bP[k] - b.bP[k])); if (i) bd = fmax(bd, fabs(a.lp[k] - b.lp[k])); }
            for (int k = 0; k < 4; ++k) bd = fmax(bd, fmax(fabs(a.qOpen[k] - b.qOpen[k]), fabs(a.qClose[k] - b.qClose[k])));
            for (int k = 0; k < 9; ++k) bd = fmax(bd, fabs(a.bR[k] - b.bR[k]));
        }
        Check(pd == 0 && bd < 6e-4, "glove bones", "largest difference %.6f (theirs written to 5 figures), parents/groups differing %d", bd, pd);
        if (bd >= 6e-4)
            for (int i = 0; i < kHandBones; ++i) {
                const HBone &a = art.handBone[i]; const ref::HBone& b = ref::kHandBone[i];
                printf("     bone %2d lp %.5f %.5f %.5f / %.5f %.5f %.5f  bP %.5f %.5f %.5f / %.5f %.5f %.5f  bR0 %.5f/%.5f\n", i, a.lp[0], a.lp[1], a.lp[2], b.lp[0], b.lp[1], b.lp[2],
                       a.bP[0], a.bP[1], a.bP[2], b.bP[0], b.bP[1], b.bP[2], a.bR[0], b.bR[0]);
            }
        std::vector<Tri> o(kHandIdx / 3), t(kHandIdx / 3);
        for (int i = 0; i < kHandIdx; ++i) {
            const HVert& a = art.handVert[art.handIndex[i]]; const ref::HVert& b = ref::kHandVert[ref::kHandIndex[i]];
            Corner ca = C(a), cb = C(b);
            for (int k = 0; k < 3; ++k) { ca.w[k] = a.w[k]; ca.b[k] = a.b[k]; cb.w[k] = b.w[k]; cb.b[k] = b.b[k]; }
            o[i / 3].c[i % 3] = ca; t[i / 3].c[i % 3] = cb;
        }
        Stats s = Match(o, t, 0.01, 1e-3); Report("glove mesh", s, 0.0025, 1e-3);
        Check(s.w < 1e-4, "glove weights", "largest difference %.6f", s.w);
        if (s.w >= 1e-4)
            for (int v = 0; v < kHandVerts; ++v)
                for (int u = 0; u < kHandVerts; ++u) {
                    const HVert& a = art.handVert[v]; const ref::HVert& b = ref::kHandVert[u];
                    if (fabs(a.u - b.u) > 1e-4 || fabs(a.v - b.v) > 1e-4 || fabs(a.p[0] - b.p[0]) > 0.01 || fabs(a.p[1] - b.p[1]) > 0.01 || fabs(a.p[2] - b.p[2]) > 0.01) continue;
                    if (fabs(a.w[0] - b.w[0]) > 1e-4 || fabs(a.w[1] - b.w[1]) > 1e-4)
                        printf("     vertex %d: bones %d %d %d weights %.6f %.6f %.6f | theirs %d %d %d %.6f %.6f %.6f\n", v, a.b[0], a.b[1], a.b[2], a.w[0], a.w[1], a.w[2], b.b[0], b.b[1], b.b[2], b.w[0], b.w[1], b.w[2]);
                }
        Stats k = Match(Indexed(art.knifeVert, art.knifeIndex, kKnifeIdx), Indexed(ref::kKnifeVert, ref::kKnifeIndex, ref::kKnifeIdx), 0.01, 1e-3);
        Report("knife", k, 0.001, 1e-3);
    }
    if (got & ART_GRIPS) {
        const char* names[kNumGripMeshes] = { "grip: rifle", "grip: pistol", "grip: SMG", "grip: shotgun", "grip: heavy repeater", "grip: concussion",
                                             "grip: bowcaster", "grip: elite beam", "grip: shotgun left hand", "grip: repeater left hand" };
        for (int g = 0; g < kNumGripMeshes; ++g) {
            const GripMesh& a = art.grip[g]; const ref::GripMesh& b = ref::kGripMesh[g];
            Stats s = Match(Indexed(a.v, a.idx, a.ni), Indexed(b.v, b.idx, b.ni), 0.02, 2e-3);
            Report(names[g], s, 0.0065, 2e-3);
            bool same = a.nv == b.nv && a.ni == b.ni && !memcmp(a.bottom, b.bottom, sizeof(a.bottom));
            Check(same, "  its counts and handle bottom", "%d/%d vertices, %d/%d corners", a.nv, b.nv, a.ni, b.ni);
        }
    }
    if (got & ART_DISPLAYS) {
        Tex("ammo counter texture", art.ammoTex, ref::kAmmoTex, kAmmoTexW * kAmmoTexH);
        const char* names[4] = { "counter: blaster", "counter: sniper", "counter: anti-armour", "counter: pistol" };
        for (int d = 0; d < 4; ++d) {
            std::vector<Tri> o(art.gunDisp[d].n / 3), t(ref::kGunDisp[d].n / 3);
            for (int i = 0; i < art.gunDisp[d].n; ++i) { const DVert& v = art.gunDisp[d].v[i]; o[i / 3].c[i % 3] = CD(v.p, v.u, v.v, v.ch); }
            for (int i = 0; i < ref::kGunDisp[d].n; ++i) { const ref::DVert& v = ref::kGunDisp[d].v[i]; t[i / 3].c[i % 3] = CD(v.p, v.u, v.v, v.ch); }
            Report(names[d], Match(o, t, 0.01, 1), 0.0005, 1);
        }
    }
    if (got & ART_CELLS) {
        Tex("power cell texture", art.magTex, ref::kMagTex, kMagTexW * kMagTexH);
        const char* names[2] = { "cell: blaster", "cell: sniper" };
        for (int c = 0; c < 2; ++c) {
            const MagMesh& a = art.magMesh[c]; const ref::MagMesh& b = ref::kMagMesh[c];
            Report(names[c], Match(List(a.v, a.n), List(b.v, b.n), 0.01, 1e-3), 0.0001, 1e-3);
            double d = 0;
            for (int k = 0; k < 3; ++k) d = fmax(d, fmax(fabs(a.bone[k] - b.bone[k]), fmax(fabs(a.lo[k] - b.lo[k]), fabs(a.hi[k] - b.hi[k]))));
            Check(d < 1e-4, "  its bone and bounds", "largest difference %.6f", d);
        }
    }
    if (got & ART_ROUND) {
        Tex("anti-armour round texture", art.roundTex, ref::kRoundTex, kRoundTexW * kRoundTexH);
        Report("anti-armour round", Match(List(art.roundVert, kRoundVerts), List(ref::kRoundVert, ref::kRoundVerts), 0.01, 1e-3), 0.0001, 1e-3);
    }
    if (got & ART_TRMAGS) {
        Tex("repeater magazine texture", art.trRifleTex, ref::kTrRifleTex, 256 * 128, 1, 64);
        Tex("shotgun shell texture", art.trShellTex, ref::kTrShellTex, 128 * 128);
        Tex("concussion cell texture", art.trCellTex, ref::kTrCellTex, 128 * 256);
        const char* names[4] = { "magazine: heavy repeater", "", "shotgun shell", "concussion cell (fallback)" };
        for (int m = 0; m < 4; ++m) {
            if (m == 1) { Check(!art.trMag[1].v && !ref::kTrMagMesh[1].v, "  (the SMG's: none)", ""); continue; }
            const TrMagMesh& a = art.trMag[m]; const ref::TrMagMesh& b = ref::kTrMagMesh[m];
            Stats s = Match(List(a.v, a.n), List(b.v, b.n), 0.01, m == 3 ? 0.35 : 1e-3);
            Report(names[m], s, 0.0001, m == 3 ? 0.35 : 1e-3, m == 3 ? 75 : 0);
            Check(a.tw == b.tw && a.th == b.th, "  its atlas size", "%dx%d", a.tw, a.th);
        }
    }
    if (got & ART_SCOPE) {
        std::vector<unsigned int> px(kScopeOvW * kScopeOvH, 0);
        int k = 0;
        for (int i = 0; i < ref::kScopeOvRuns && k < (int)px.size(); ++i) { unsigned int c = ref::kScopeOvRLE[2 * i], v = ref::kScopeOvRLE[2 * i + 1]; while (c-- && k < (int)px.size()) px[k++] = v; }
        Tex("sniper overlay", art.scopeOv, px.data(), kScopeOvW * kScopeOvH);
    }
    // ---- the full body's own hands: the glove's bones as ue2.cpp used them (bodyhand_data.h), and each grip
    auto qd = [](const float* a, const float* b) {               // (a turn's sign doesn't matter: q and -q are the same turn)
        double d1 = 0, d2 = 0;
        for (int k = 0; k < 4; ++k) { d1 = fmax(d1, fabs(a[k] - b[k])); d2 = fmax(d2, fabs(a[k] + b[k])); }
        return fmin(d1, d2);
    };
    if (got & ART_GLOVE) {
        double dl = 0, dq = 0, df = 0;
        for (int b = 0; b < 15; ++b) {
            const HBone& h = art.handBone[b + 1];
            for (int k = 0; k < 3; ++k) dl = fmax(dl, fabs(h.lp[k] - ref::kBHLP[b][k]));
            dq = fmax(dq, fmax(qd(h.qOpen, ref::kBHOpen[b]), qd(h.qClose, ref::kBHClose[b])));
            if (h.group != ref::kBHGroup[b]) dq = 9;
        }
        float wl = sqrtf(art.handBone[0].lp[0] * art.handBone[0].lp[0] + art.handBone[0].lp[1] * art.handBone[0].lp[1] + art.handBone[0].lp[2] * art.handBone[0].lp[2]);
        float rl = sqrtf(ref::kBHWristLP[0] * ref::kBHWristLP[0] + ref::kBHWristLP[1] * ref::kBHWristLP[1] + ref::kBHWristLP[2] * ref::kBHWristLP[2]);
        for (int k = 0; k < 9; ++k) df = fmax(df, fabs(art.handBone[0].bR[k] - ref::kBHGloveWR[k]));
        for (int k = 0; k < 3; ++k) df = fmax(df, fabs(art.handBone[0].bP[k] - ref::kBHGloveWT[k]));
        Check(dl < 6e-5 && fabs(wl - rl) < 2e-4, "body hands: finger bones", "largest place difference %.6f (theirs to 6 figures), forearm %.5f / %.5f", dl, wl, rl);
        Check(dq < 2e-5, "body hands: open and closed", "largest difference %.6f (and the finger groups)", dq);
        Check(df < 6e-5, "body hands: the glove's frame", "largest difference %.6f (theirs to 5 figures)", df);
    }
    if (got & ART_GRIPS) {
        double dr = 0, dt = 0, dq = 0, db = 0; int sd = 0;
        for (int g = 0; g < kNumGripMeshes; ++g) {
            const BodyGrip& a = art.bodyGrip[g]; const ref::BHGrip& b = ref::kBHGrip[g];
            if (a.side != b.side) ++sd;
            for (int k = 0; k < 9; ++k) dr = fmax(dr, fabs(a.wR[k] - b.wR[k]));
            for (int k = 0; k < 3; ++k) { dt = fmax(dt, fabs(a.wT[k] - b.wT[k])); db = fmax(db, fabs(a.bottom[k] - b.bottom[k])); }
            double gq = 0;
            for (int f = 0; f < 15; ++f) gq = fmax(gq, qd(a.q[f], b.q[f]));
            dq = fmax(dq, gq);
            if (gq >= 2e-5) printf("     grip %d: fingers differ by %.6f\n", g, gq);
        }
        Check(sd == 0 && dr < 2e-5 && dt == 0 && db == 0, "body hands: the grips' wrists", "turn %.6f, place %.6f, handle bottom %.6f, sides differing %d", dr, dt, db, sd);
        Check(dq < 2e-5, "body hands: the grips' fingers", "largest difference %.6f", dq);
    }
    // ---- the gun models' parts: the same points as module_data.h (written to 4 figures) and the modules' boxes
    if (got & ART_PARTS) {
        struct RefPart { const char* name; const float (*p)[3]; int n; const float* box; bool boxExact; };
        const RefPart rp[PART_N] = {
            { "sniper module", ref::kModSniperPt, ref::kModSniperPts, ref::kModSniperBox, true },
            { "anti-armour module", ref::kModAntiArmorPt, ref::kModAntiArmorPts, ref::kModAntiArmorBox, true },
            { "blaster barrel", ref::kModBlasterPt, ref::kModBlasterPts, ref::kModBlasterBox, true },
            { "SMG clip", ref::kSmgClipPt, ref::kSmgClipPts, ref::kSmgClipBox, false },
            { "SMG latch", ref::kSmgLatchPt, ref::kSmgLatchPts, ref::kSmgLatchBox, false },
            { "shotgun slide", ref::kSgSlidePt, ref::kSgSlidePts, ref::kSgSlideBox, false },
            { "shotgun window shells", ref::kSgShellsPt, ref::kSgShellsPts, ref::kSgShellsBox, false },
            { "concussion cell", ref::kCcCellPt, ref::kCcCellPts, ref::kCcCellBox, false },
            { "concussion grip", ref::kCcGripPt, ref::kCcGripPts, ref::kCcGripBox, false },
            { "bowcaster bar", ref::kBcShellPt, ref::kBcShellPts, ref::kBcShellBox, false },
            { "rocket drum", ref::kRlDrumPt, ref::kRlDrumPts, ref::kRlDrumBox, false },
            { "rocket drum's rockets", ref::kRlRocketsPt, ref::kRlRocketsPts, ref::kRlRocketsBox, false },
            { "bottom tube's rocket", ref::kRlRocketAPt, ref::kRlRocketAPts, ref::kRlRocketABox, false },
        };
        auto within = [](const float* p, const float (*set)[3], int n, double e) {
            for (int i = 0; i < n; ++i) if (fabs(p[0] - set[i][0]) < e && fabs(p[1] - set[i][1]) < e && fabs(p[2] - set[i][2]) < e) return true;
            return false;
        };
        for (int i = 0; i < PART_N; ++i) {
            const PartPts& a = art.part[i]; const RefPart& b = rp[i];
            int ours = 0, theirs = 0;
            for (int k = 0; k < a.n; ++k) ours += within(a.p[k], b.p, b.n, 0.0055);
            for (int k = 0; k < b.n; ++k) theirs += within(b.p[k], a.p, a.n, 0.0055);
            double bd = 0; bool inside = true;
            for (int k = 0; k < 6; ++k) bd = fmax(bd, fabs(a.box[k] - b.box[k]));
            const float e = b.boxExact ? 0.00501f : 1e-5f;             // (a module's box: to the hundredth)
            for (int k = 0; k < a.n; ++k) for (int d = 0; d < 3; ++d) inside = inside && a.p[k][d] >= a.box[d] - e && a.p[k][d] <= a.box[3 + d] + e;
            char what[64]; snprintf(what, sizeof(what), "part: %s", b.name);
            Check(ours == a.n && theirs == b.n && inside && (b.boxExact ? bd == 0 : bd < 0.011), what, "%d points (theirs %d): ours among theirs %d, theirs among ours %d; box %.4f from theirs%s",
                  a.n, b.n, ours, theirs, bd, inside ? "" : " (A POINT OUTSIDE IT)");
        }
        if (argc > 2) {
            FILE* f = fopen(argv[2], "w");
            if (f) {
                for (int i = 0; i < PART_N; ++i) {
                    const PartPts& a = art.part[i];
                    fprintf(f, "part %d %d %.9g %.9g %.9g %.9g %.9g %.9g\n", i, a.n, a.box[0], a.box[1], a.box[2], a.box[3], a.box[4], a.box[5]);
                    for (int k = 0; k < a.n; ++k) fprintf(f, "%.9g %.9g %.9g\n", a.p[k][0], a.p[k][1], a.p[k][2]);
                }
                fclose(f);
                printf("     (the parts written to %s)\n", argv[2]);
            }
        }
        // the heavy repeater's counter: the same triangles, in the same order, corners the same way round
        const ref::CtrTri* t = ref::kCtrTrandoshanRifle;
        double dp = 0, du = 0; int chBad = 0;
        for (int i = 0; i < 6; ++i) {
            const CtrTri& a = art.ctrTranRifle[i];
            if (a.ch != t[i].ch || a.part != t[i].part) ++chBad;
            for (int j = 0; j < 3; ++j) for (int k = 0; k < 3; ++k) dp = fmax(dp, fabs(a.p[j][k] - t[i].p[j][k]));
            for (int j = 0; j < 3; ++j) for (int k = 0; k < 2; ++k) du = fmax(du, fabs(a.uv[j][k] - t[i].uv[j][k]));
        }
        Check(dp < 6e-4 && du < 6e-5 && chBad == 0, "counter: heavy repeater", "largest place difference %.5f (theirs to 3 decimals), uv %.6f, channels differing %d", dp, du, chBad);
    }
    printf(g_fail ? "\n%d CHECKS FAILED\n" : "\nall checks passed\n", g_fail);
    return g_fail ? 1 : 0;
}
