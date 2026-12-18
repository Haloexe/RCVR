// Tries the hand-signal recogniser (src/handsign.h) on made-up hands - no game, no headset.
//   cl /O2 /EHsc tools\signtest.cpp /Fe:build\signtest.exe && build\signtest.exe
// Each case is a hand path (metres from your eyes: x forward, y right, z up) sampled at 90 Hz, with a little tracking
// noise; the velocity is the path's own (as SteamVR gives it), noisy too.
#include "../src/handsign.h"
#include <stdlib.h>
#include <string.h>
#include <vector>
#include <functional>

static const float kPi = 3.14159265358979f;
struct Case { const char* name; int want; std::function<SgVec(float)> path; float len; };

static float Smooth(float u) { if (u <= 0) return 0; if (u >= 1) return 1; return 0.5f - 0.5f * cosf(u * kPi); }   // 0..1 ease
static float Bump(float u) { if (u <= 0 || u >= 1) return 0; return 0.5f - 0.5f * cosf(u * 2 * kPi); }           // 0..1..0
static SgVec V(float x, float y, float z) { SgVec r = { x, y, z }; return r; }
static SgVec Lerp(SgVec a, SgVec b, float k) { return V(a.x + (b.x - a.x) * k, a.y + (b.y - a.y) * k, a.z + (b.z - a.z) * k); }
static float Noise(float a) { return ((rand() / (float)RAND_MAX) * 2.0f - 1.0f) * a; }

static int Run(const Case& c, const SignParams& P, char* how, size_t howLen)
{
    const float dt = 1.0f / 90.0f;
    std::vector<SignSample> S;
    float path = 0.0f;
    SgVec prevP = c.path(0.0f);
    for (float t = 0.0f; t <= c.len; t += dt) {
        SgVec p = c.path(t), a = c.path(t - 0.004f), b = c.path(t + 0.004f);
        SignSample s;
        s.t = t;
        s.p = V(p.x + Noise(0.002f), p.y + Noise(0.002f), p.z + Noise(0.002f));
        s.v = V((b.x - a.x) / 0.008f + Noise(0.04f), (b.y - a.y) / 0.008f + Noise(0.04f), (b.z - a.z) / 0.008f + Noise(0.04f));
        if (!S.empty()) { float dx = s.p.x - prevP.x, dy = s.p.y - prevP.y, dz = s.p.z - prevP.z; path += sqrtf(dx * dx + dy * dy + dz * dz); }
        prevP = s.p;
        S.push_back(s);
    }
    return SignClassify(S.data(), (int)S.size(), path, P, how, howLen);
}

// Replay: signtest rcvr_signs.csv [PushSpeed=.. PushCm=.. DropCm=.. HighCm=.. CircleDeg=..] - every sign recorded in
// the game (SignDump) classified again with these settings, beside what the game made of it.
static int g_label[4096];                                  // replay: what each sign was meant to be (-2 = not said)
static int Replay(const char* path, SignParams P)
{
    int wrong = 0, labelled = 0;
    FILE* f = fopen(path, "r");
    if (!f) { printf("can't open %s\n", path); return 2; }
    char line[256];
    std::vector<SignSample> S; int cur = -1, curRes = 0, n = 0, changed = 0;
    auto flush = [&]() {
        if (S.empty()) return;
        float path = 0.0f;
        for (size_t i = 1; i < S.size(); ++i) {
            float dx = S[i].p.x - S[i - 1].p.x, dy = S[i].p.y - S[i - 1].p.y, dz = S[i].p.z - S[i - 1].p.z;
            path += sqrtf(dx * dx + dy * dy + dz * dz);
        }
        char how[400];
        int got = SignClassify(S.data(), (int)S.size(), path, P, how, sizeof(how));
        static const char* nm[5] = { "none", "S&D", "FormUp", "?", "Recall" };
        const int want = cur >= 0 && cur < 4096 ? g_label[cur] : -2;
        const char* mark = want == -2 ? "     " : got == want ? "ok   " : "WRONG";
        if (want != -2) { ++labelled; if (got != want) ++wrong; }
        printf("#%-3d %s meant %-7s game %-7s now %-7s %s | %s\n", cur, mark, want == -2 ? "?" : nm[want + 1], nm[curRes + 1],
               nm[got + 1], got != curRes ? "<- changed" : "          ", how);
        ++n; if (got != curRes) ++changed;
        S.clear();
    };
    fgets(line, sizeof(line), f);                          // (the header)
    while (fgets(line, sizeof(line), f)) {
        int id, res; SignSample s;
        if (sscanf(line, "%d,%d,%f,%f,%f,%f,%f,%f,%f", &id, &res, &s.t, &s.p.x, &s.p.y, &s.p.z, &s.v.x, &s.v.y, &s.v.z) != 9) continue;
        if (id != cur) { flush(); cur = id; curRes = res; }
        S.push_back(s);
    }
    flush();
    fclose(f);
    printf("%d signs, %d classified differently now; %d of %d labelled ones wrong\n", n, changed, wrong, labelled);
    return wrong ? 1 : 0;
}

int main(int argc, char** argv)
{
    srand(12345);
    for (int k = 0; k < 4096; ++k) g_label[k] = -2;
    SignParams P = { 0.9f, 7.0f, 18.0f, 25.0f, 270.0f };
    for (int i = 2; i < argc; ++i) {
        float v;
        if (sscanf(argv[i], "PushSpeed=%f", &v) == 1) P.pushSpeed = v;
        else if (sscanf(argv[i], "PushCm=%f", &v) == 1) P.pushCm = v;
        else if (sscanf(argv[i], "DropCm=%f", &v) == 1) P.dropCm = v;
        else if (sscanf(argv[i], "HighCm=%f", &v) == 1) P.highCm = v;
        else if (sscanf(argv[i], "CircleDeg=%f", &v) == 1) P.circleDeg = v;
        else if (strncmp(argv[i], "labels=", 7) == 0) {          // labels=13-17:0,18-22:1,23-27:3 (0 S&D, 1 Form Up, 3 Recall)
            const char* q = argv[i] + 7;
            int a, b, lab, used;
            while (sscanf(q, "%d-%d:%d%n", &a, &b, &lab, &used) == 3) {
                for (int k = a; k <= b && k < 4096; ++k) if (k >= 0) g_label[k] = lab;
                q += used; if (*q == ',') ++q;
            }
        }
    }
    if (argc > 1) return Replay(argv[1], P);
    const SgVec rest = V(0.25f, -0.22f, -0.45f);     // the free hand low and in front, as it is in play
    std::vector<Case> cs;
    // ---- Search & Destroy: two waves forward, palm first. Measured (session 2): 50-70 cm forward, 6-11 cm sideways,
    // 17-19 cm up and down - each wave a long thin loop beside you (forward high, back low)
    auto wave = [=](float len, float height, float T, float lead) {
        return [=](float t) {
            SgVec base = V(0.10f, -0.20f, -0.10f);
            float u = t - lead;
            if (u < 0.0f) return Lerp(rest, base, Smooth(t / lead));
            float k = u < 2.0f * T ? u / T : 2.0f;                 // two loops, then still
            float ph = 2.0f * kPi * k;
            return V(base.x + 0.5f * len * (1.0f - cosf(ph)), base.y + 0.02f * sinf(ph), base.z + 0.5f * height * sinf(ph)); };
    };
    cs.push_back({ "S&D: two waves 60 cm, as measured", SIGN_SEARCH_DESTROY, wave(0.60f, 0.17f, 0.40f, 0.15f), 1.2f });
    cs.push_back({ "S&D: two quicker waves 45 cm", SIGN_SEARCH_DESTROY, wave(0.45f, 0.12f, 0.30f, 0.10f), 0.9f });
    cs.push_back({ "S&D: two waves 45 cm, 20 cm high", SIGN_SEARCH_DESTROY, wave(0.45f, 0.20f, 0.35f, 0.10f), 1.0f });
    cs.push_back({ "S&D: two straight pushes 30 cm", SIGN_SEARCH_DESTROY, [=](float t) {
        SgVec base = V(0.20f, -0.20f, -0.25f);
        float x = 0.30f * (Bump((t - 0.10f) / 0.40f) + Bump((t - 0.55f) / 0.40f));
        return V(base.x + x, base.y, base.z - 0.1f * x); }, 1.2f });
    // ---- Form Up: hand up by the face, then brought down
    cs.push_back({ "Form Up: from rest up to the face, then down 30 cm", SIGN_FORM_UP, [=](float t) {
        SgVec up = V(0.22f, -0.18f, -0.02f), down = V(0.24f, -0.18f, -0.32f);
        if (t < 0.6f) return Lerp(rest, up, Smooth(t / 0.5f));
        return Lerp(up, down, Smooth((t - 0.75f) / 0.30f)); }, 1.3f });
    cs.push_back({ "Form Up: already up, short drop 20 cm", SIGN_FORM_UP, [=](float t) {
        SgVec up = V(0.20f, -0.15f, -0.10f), down = V(0.22f, -0.15f, -0.30f);
        return Lerp(up, down, Smooth((t - 0.15f) / 0.35f)); }, 0.8f });
    cs.push_back({ "Form Up: drop with a little forward push", SIGN_FORM_UP, [=](float t) {
        SgVec up = V(0.20f, -0.18f, 0.0f), down = V(0.30f, -0.18f, -0.28f);
        if (t < 0.6f) return Lerp(rest, up, Smooth(t / 0.5f));
        return Lerp(up, down, Smooth((t - 0.7f) / 0.30f)); }, 1.2f });
    // ---- Recall: a circle. Measured (session 2): level, like a lasso - 40-54 cm forward, 24-29 cm sideways, 11-18 cm
    // up and down, about twice round (550-780 deg), clockwise seen from above
    auto lasso = [=](float rx, float ry, float dir, float turns, float tilt) {
        return [=](float t) {
            SgVec c = V(0.25f, -0.15f, 0.05f);
            const float raise = 0.25f;
            if (t < raise) return Lerp(rest, V(c.x + rx, c.y, c.z), Smooth(t / raise));
            float a = dir * 2.0f * kPi * turns * Smooth((t - raise) / 0.8f);       // 0 = in front of the centre
            return V(c.x + rx * cosf(a), c.y + ry * sinf(a), c.z + tilt * rx * cosf(a)); };
    };
    cs.push_back({ "Recall: lasso twice round, clockwise from above", SIGN_RECALL, lasso(0.22f, 0.13f, 1.0f, 2.0f, 0.2f), 1.2f });
    cs.push_back({ "Recall: lasso once round", SIGN_RECALL, lasso(0.20f, 0.13f, 1.0f, 1.0f, 0.2f), 1.2f });
    cs.push_back({ "Recall: lasso anticlockwise", SIGN_RECALL, lasso(0.20f, 0.13f, -1.0f, 1.5f, 0.0f), 1.2f });
    cs.push_back({ "Recall: lasso tipped 35 deg", SIGN_RECALL, lasso(0.20f, 0.13f, 1.0f, 1.5f, 0.7f), 1.2f });
    auto circle = [=](float r, float dir, float raise, float turns, float fwdDrift) {      // upright, facing you
        return [=](float t) {
            SgVec c = V(0.25f, -0.20f, 0.0f);
            if (t < raise) return Lerp(rest, V(c.x, c.y + r, c.z), Smooth(t / raise));
            float a = dir * 2.0f * kPi * turns * Smooth((t - raise) / 1.0f);      // 0 = right of the centre
            return V(c.x + fwdDrift * (t - raise), c.y + r * cosf(a), c.z + r * sinf(a)); };
    };
    cs.push_back({ "none: upright circle facing you (Recall is a level one)", SIGN_NONE, circle(0.12f, -1.0f, 0.4f, 1.0f, 0.0f), 1.6f });
    // ---- not a sign
    cs.push_back({ "none: hand still", SIGN_NONE, [=](float) { return rest; }, 0.8f });
    cs.push_back({ "none: one push only", SIGN_NONE, [=](float t) {
        float x = 0.15f * Bump((t - 0.1f) / 0.4f); return V(rest.x + x, rest.y, rest.z); }, 0.8f });
    cs.push_back({ "none: hand raised only", SIGN_NONE, [=](float t) {
        return Lerp(rest, V(0.22f, -0.18f, -0.02f), Smooth(t / 0.5f)); }, 0.8f });
    cs.push_back({ "none: hand lowered from the waist (too low to start)", SIGN_NONE, [=](float t) {
        return Lerp(V(0.25f, -0.22f, -0.40f), V(0.25f, -0.22f, -0.65f), Smooth(t / 0.4f)); }, 0.7f });
    cs.push_back({ "none: half a circle", SIGN_NONE, circle(0.10f, -1.0f, 0.4f, 0.5f, 0.0f), 1.6f });
    cs.push_back({ "none: side to side wave", SIGN_NONE, [=](float t) {
        return V(0.25f, -0.20f + 0.12f * sinf(t * 2 * kPi * 2.0f), -0.10f); }, 1.0f });

    int bad = 0;
    for (const Case& c : cs) {
        char how[400];
        int got = Run(c, P, how, sizeof(how));
        bool ok = got == c.want;
        if (!ok) ++bad;
        printf("%-4s %-52s want %2d got %2d  | %s\n", ok ? "ok" : "FAIL", c.name, c.want, got, how);
    }
    printf("%d of %d cases wrong\n", bad, (int)cs.size());
    return bad ? 1 : 0;
}
