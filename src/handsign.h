// Squad orders by hand signal: the sign recogniser on its own (motion.cpp records the hand while Y is held;
// tools/signtest.cpp tries it on made-up hands and on recorded ones).
// No game or SteamVR in here.
//
// It goes by the path's shape, not by its look from in front (from in front, a big forward wave looks like a
// circle). Tuned on signs recorded in play (tools/data_session*_rcvr_signs.csv):
//   Recall .......... a level circle, like a lasso: seen from above the path is round (not a long thin one), at least
//                     4 cm across its short way (standard deviation), and goes round its middle circleDeg or more.
//                     Raising the hand into it first doesn't matter (that's up / down, not seen from above).
//   Form Up ......... brought down dropCm or more, from no lower than highCm below your eyes, the hand travelling more
//                     up and down than forward / back or sideways
//   Search & Destroy  two pushes forward (pushSpeed, pushCm), the hand travelling 1.2x more forward / back than up /
//                     down and 1.5x more than sideways
#pragma once
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

struct SgVec { float x, y, z; };                     // x forward, y right, z up - your facing as Y went down
struct SignSample { float t; SgVec p, v; };           // seconds since Y went down; the hand from your eyes (metres)
                                                      // and its velocity (metres a second)
struct SignParams {
    float pushSpeed;    // Search & Destroy: each push at least this fast forward (m/s)...
    float pushCm;       // ...and this far (cm)
    float dropCm;       // Form Up: brought down at least this far (cm)...
    float highCm;       // ...from no lower than this far below your eyes (cm)
    float circleDeg;    // Recall: round its middle at least this far (degrees, 360 = once round), either way
};
enum { SIGN_NONE = -1, SIGN_SEARCH_DESTROY = 0, SIGN_FORM_UP = 1, SIGN_RECALL = 3 };   // (the game's F1, F2, F4)

static inline float SgWrapPi(float a)
{
    const float pi = 3.14159265358979f;
    while (a > pi) a -= 2.0f * pi;
    while (a < -pi) a += 2.0f * pi;
    return a;
}

static int SgCmpF(const void* a, const void* b) { float x = *(const float*)a, y = *(const float*)b; return x < y ? -1 : x > y; }

// What the hand did while Y was held: the order it signs, or SIGN_NONE. 'how' gets the measurements either way
// (rcvr.log's "Hand signal: ..." lines - what the Sign* settings are tuned by).
static int SignClassify(const SignSample* S, int n, float path, const SignParams& P, char* how, size_t howLen)
{
    if (how && howLen) how[0] = 0;
    if (n < 3) return SIGN_NONE;
    // ---- seen from above (forward, right): the path's middle, its spread both ways (PCA), how far round the middle it goes
    double cx = 0, cy = 0;
    for (int i = 0; i < n; ++i) { cx += S[i].p.x; cy += S[i].p.y; }
    cx /= n; cy /= n;
    double sxx = 0, syy = 0, sxy = 0;
    for (int i = 0; i < n; ++i) {
        const double dx = S[i].p.x - cx, dy = S[i].p.y - cy;
        sxx += dx * dx; syy += dy * dy; sxy += dx * dy;
    }
    sxx /= n; syy /= n; sxy /= n;
    const double mid = 0.5 * (sxx + syy), dev = sqrt(0.25 * (sxx - syy) * (sxx - syy) + sxy * sxy);
    const double lmax = mid + dev, lmin = mid - dev > 0 ? mid - dev : 0;
    const float roundness = lmax > 1e-12 ? (float)sqrt(lmin / lmax) : 0.0f;     // 0 a line .. 1 round
    const float across = (float)sqrt(lmin);                                     // its short way (std, metres)
    float wind = 0.0f;
    {
        float* r = (float*)malloc(sizeof(float) * n);
        float* rs = (float*)malloc(sizeof(float) * n);
        if (r && rs) {
            for (int i = 0; i < n; ++i) { r[i] = (float)hypot(S[i].p.x - cx, S[i].p.y - cy); rs[i] = r[i]; }
            qsort(rs, n, sizeof(float), SgCmpF);
            const float rmed = rs[n / 2];
            bool have = false; float last = 0.0f; double tot = 0.0;
            for (int i = 0; i < n; ++i) {
                if (r[i] < 0.25f * rmed) continue;                  // (near the middle the angle means nothing)
                const float a = (float)atan2(S[i].p.y - cy, S[i].p.x - cx);
                if (have) tot += SgWrapPi(a - last);
                last = a; have = true;
            }
            wind = (float)fabs(tot) * 57.2957795f;
        }
        free(r); free(rs);
    }
    // ---- how far the hand travelled forward / back, sideways and up / down (metres)
    float trav[3] = { 0, 0, 0 };
    for (int i = 1; i < n; ++i) {
        trav[0] += fabsf(S[i].p.x - S[i - 1].p.x); trav[1] += fabsf(S[i].p.y - S[i - 1].p.y); trav[2] += fabsf(S[i].p.z - S[i - 1].p.z);
    }
    // ---- pushes forward: faster than pushSpeed forward, on until the hand stops - each pushCm or more from where the
    // hand was furthest back before it
    int pushes = 0; float bestPush = 0.0f, fastest = 0.0f;
    {
        bool in = false; float startX = 0.0f, maxX = 0.0f, lowX = S[0].p.x;
        for (int i = 0; i < n; ++i) {
            const SignSample& s = S[i];
            if (s.v.x > fastest) fastest = s.v.x;
            if (!in) {
                if (s.p.x < lowX) lowX = s.p.x;
                if (s.v.x > P.pushSpeed) { in = true; startX = lowX; maxX = s.p.x; }
            } else {
                if (s.p.x > maxX) maxX = s.p.x;
                if (s.v.x < 0.15f || i == n - 1) {               // stopped (or on its way back): that push is over
                    float d = maxX - startX;
                    if (d > bestPush) bestPush = d;
                    if (d * 100.0f >= P.pushCm) ++pushes;
                    in = false; lowX = s.p.x;
                }
            }
        }
    }
    // ---- brought down: the most the hand came down from the highest it had been, and how high (from your eyes) that was
    float drop = 0.0f, dropTop = 0.0f;
    {
        int top = 0;
        for (int i = 1; i < n; ++i) {
            if (S[i].p.z > S[top].p.z) top = i;
            float d = S[top].p.z - S[i].p.z;
            if (d > drop) { drop = d; dropTop = S[top].p.z; }
        }
    }
    if (how && howLen)
        snprintf(how, howLen, "%.2f s, hand moved %.0f cm; seen from above: round %.2f, %.1f cm across, %.0f deg round its "
                 "middle; travel %.0f fwd / %.0f side / %.0f up cm; pushes %d (longest %.0f cm, fastest %.1f m/s); "
                 "down %.0f cm from %.0f cm %s your eyes",
                 S[n - 1].t, path * 100.0f, roundness, across * 100.0f, wind, trav[0] * 100.0f, trav[1] * 100.0f, trav[2] * 100.0f,
                 pushes, bestPush * 100.0f, fastest, drop * 100.0f, fabsf(dropTop) * 100.0f, dropTop >= 0.0f ? "above" : "below");
    if (roundness >= 0.35f && across >= 0.04f && wind >= P.circleDeg) return SIGN_RECALL;
    if (drop * 100.0f >= P.dropCm && dropTop >= -P.highCm * 0.01f && trav[2] >= trav[0] && trav[2] >= trav[1]) return SIGN_FORM_UP;
    if (pushes >= 2 && trav[0] >= 1.2f * trav[2] && trav[0] >= 1.5f * trav[1]) return SIGN_SEARCH_DESTROY;
    return SIGN_NONE;
}
