// RCVR - the game's own models and textures, read from the player's copy of the game when it starts (art.h).
//
// Nothing of the game's art is built into RCVR. What RCVR draws with is made here from the game's packages, step
// by step the way it was first made: these files only hold the recipes (which model, which of its parts, how it's
// placed, which pixels of which texture), and the measurements RCVR took of how the pieces sit (where a hand holds a
// gun, how far a counter stands off its panel). Everything is checked as it's made - a piece whose counts don't
// come out as they should isn't used, and the code that draws it does without. The same goes for what RCVR measures
// on the game's models: the hand's bones and poses, and which vertices of each gun make the parts it takes apart.
//
// The packages (Unreal Engine 2 as this game writes them, version 157/158): a header, a name table, an import table
// and an export table, then each object's data - its tagged properties up to "None", then its own data. The model
// formats follow UE Viewer's reading of them (Konstantin Nosov, MIT licence); the texture shrinking is Pillow's
// Lanczos filter, done the way Pillow does it (HPND licence) - see THIRD-PARTY-NOTICES.txt.
//
// This file is plain C++ (no Windows calls but the thread at the end): tools/arttest.cpp builds it on its own and
// checks what it makes, piece by piece.
#include "art.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <string>
#include <vector>
#include <map>
#include <array>
#include <functional>
#include <algorithm>

Art g_art;

namespace {

ArtLogFn s_log = nullptr;
bool s_moddedCompat = true;
#define ALOG(...) do { if (s_log) s_log(__VA_ARGS__); } while (0)

// ============================================================ reading bytes
struct Rd {
    const uint8_t* d; size_t n, p; bool ok;
    Rd(const uint8_t* d_, size_t n_, size_t p_ = 0) : d(d_), n(n_), p(p_), ok(true) {}
    bool need(size_t k) { if (!ok || p > n || k > n - p) { ok = false; return false; } return true; }
    uint8_t  u8()  { if (!need(1)) return 0; return d[p++]; }
    uint16_t u16() { if (!need(2)) return 0; uint16_t v = (uint16_t)(d[p] | (d[p + 1] << 8)); p += 2; return v; }
    int16_t  i16() { return (int16_t)u16(); }
    uint32_t u32() { if (!need(4)) return 0; uint32_t v; memcpy(&v, d + p, 4); p += 4; return v; }
    int32_t  i32() { return (int32_t)u32(); }
    float    f32() { if (!need(4)) return 0; float v; memcpy(&v, d + p, 4); p += 4; return v; }
    void     skip(size_t k) { if (need(k)) p += k; }
    // a compact index: sign and 6 bits in the first byte, then 7 bits a byte (the fifth byte, if any, all 8)
    int idx()
    {
        uint8_t c = u8(); bool neg = (c & 0x80) != 0; uint32_t v = c & 0x3F;
        if (c & 0x40) {
            int sh = 6;
            for (int i = 0; i < 4; ++i) {
                c = u8();
                if (i == 3) { v |= (uint32_t)c << sh; break; }
                v |= (uint32_t)(c & 0x7F) << sh; sh += 7;
                if (!(c & 0x80)) break;
            }
        }
        if (v > 0x7FFFFFF) { ok = false; return 0; }
        return neg ? -(int)v : (int)v;
    }
    // an array's count (sane)
    int count(int most = 4000000) { int c = idx(); if (c < 0 || c > most) { ok = false; return 0; } return c; }
};

// ============================================================ a package
struct Package {
    std::string path;
    int ver = 0, lic = 0;
    long size = 0;
    std::vector<std::string> names;
    struct Imp { int clsPkg, clsName, pkg, name; };
    std::vector<Imp> imps;
    struct Exp { int cls, super, pkg, name; uint32_t flags; int size, off; };
    std::vector<Exp> exps;

    const std::string& Name(int i) const { static const std::string none; return (i >= 0 && i < (int)names.size()) ? names[i] : none; }
    // an object reference's name (> 0 an export, < 0 an import)
    std::string ObjName(int ref) const
    {
        if (ref > 0 && ref <= (int)exps.size()) return Name(exps[ref - 1].name);
        if (ref < 0 && -ref <= (int)imps.size()) return Name(imps[-ref - 1].name);
        return "";
    }
    std::string ClassOf(const Exp& e) const { return e.cls == 0 ? "Class" : ObjName(e.cls); }
    std::string OuterOf(const Exp& e) const { return ObjName(e.pkg); }
    bool ReadTables(const uint8_t* d, size_t n)
    {
        names.clear(); imps.clear(); exps.clear();
        Rd r(d, n);
        uint32_t tag = r.u32(); ver = r.u16(); lic = r.u16(); r.u32();
        int nc = r.i32(), no = r.i32(), ec = r.i32(), eo = r.i32(), ic = r.i32(), io = r.i32();
        if (!r.ok || tag != 0x9E2A83C1u || nc <= 0 || nc > 1000000 || ec < 0 || ec > 1000000 || ic < 0 || ic > 1000000) return false;
        r.p = (size_t)no;
        for (int i = 0; i < nc && r.ok; ++i) {
            int len;
            if (ver >= 64) len = r.idx();
            else { size_t e = r.p; while (e < n && d[e]) ++e; len = (int)(e - r.p) + 1; }
            if (len < 0 || !r.need((size_t)len + 4)) return false;
            std::string s((const char*)d + r.p, (size_t)len);
            while (!s.empty() && s.back() == 0) s.pop_back();
            names.push_back(s); r.p += (size_t)len + 4;
        }
        r.p = (size_t)io;
        for (int i = 0; i < ic && r.ok; ++i) {
            Imp m; m.clsPkg = r.idx(); m.clsName = r.idx(); m.pkg = r.i32(); m.name = r.idx(); imps.push_back(m);
        }
        if (!r.ok) return false;
        // The export table, in the layout of its version - or, if that doesn't read (v165: a package a mod's tools wrote),
        // in one of the others this game's packages come in.
        for (int k = 0; k < 4; ++k) {
            const bool extra = (ver >= 159) != ((k & 1) != 0), wide = (ver >= 151) != ((k & 2) != 0);
            if (ReadExports(Rd(d, n, (size_t)eo), ec, extra, wide)) return true;
        }
        return false;
    }
    bool ReadExports(Rd r, int ec, bool extra, bool wide)
    {
        exps.clear();
        for (int i = 0; i < ec && r.ok; ++i) {
            Exp e; e.cls = r.idx(); e.super = r.idx(); e.pkg = r.i32();
            if (extra) r.idx();                               // (this game's newest packages: one more index here)
            e.name = r.idx(); e.flags = r.u32();
            if (wide) { e.size = r.i32(); e.off = r.i32(); }
            else { e.size = r.idx(); e.off = e.size > 0 ? r.idx() : 0; }
            if (e.name < 0 || e.name >= (int)names.size() || e.size < 0 || e.off < 0 || (long long)e.off + e.size > size) return false;
            exps.push_back(e);
        }
        return r.ok;
    }
    // Open it and read its tables (at the start of the file: a bigger piece of it each time until they fit).
    bool Open(const std::string& file)
    {
        path = file;
        FILE* f = fopen(path.c_str(), "rb");
        if (!f) return false;
        fseek(f, 0, SEEK_END); size = ftell(f); fseek(f, 0, SEEK_SET);
        bool ok = false;
        for (long want = 262144; size > 36 && !ok; want *= 4) {
            long n = want < size ? want : size;
            std::vector<uint8_t> d((size_t)n);
            fseek(f, 0, SEEK_SET);
            bool rd = fread(d.data(), 1, (size_t)n, f) == (size_t)n;
            ok = rd && ReadTables(d.data(), (size_t)n);
            if (n >= size || !rd) break;
        }
        fclose(f);
        return ok;
    }
    static bool SameNoCase(const std::string& a, const char* b)
    {
        size_t i = 0;
        for (; i < a.size() && b[i]; ++i) {
            const int x = a[i] >= 'A' && a[i] <= 'Z' ? a[i] + 32 : a[i], y = b[i] >= 'A' && b[i] <= 'Z' ? b[i] + 32 : b[i];
            if (x != y) return false;
        }
        return i == a.size() && !b[i];
    }
    const Exp* Find(const char* name, const char* cls, const char* outer = nullptr) const
    {
        for (const Exp& e : exps)
            if (Name(e.name) == name && ClassOf(e) == cls && (!outer || OuterOf(e) == outer)) return &e;
        for (const Exp& e : exps)                             // (the engine's names have no case; a mod's may be typed otherwise,
            if (SameNoCase(Name(e.name), name) && SameNoCase(ClassOf(e), cls)) return &e;   //  its groups named otherwise)
        return nullptr;
    }
    bool Read(const Exp& e, std::vector<uint8_t>& out) const
    {
        if (e.size <= 0 || e.size > 128 * 1024 * 1024) return false;
        FILE* f = fopen(path.c_str(), "rb");
        if (!f) return false;
        out.resize((size_t)e.size);
        bool ok = fseek(f, e.off, SEEK_SET) == 0 && fread(out.data(), 1, (size_t)e.size, f) == (size_t)e.size;
        fclose(f);
        return ok;
    }
    // tagged properties up to "None" (returns false on a malformed list); `fmt` gets a byte property "Format"
    bool SkipProps(Rd& r, int* fmt = nullptr, int* palette = nullptr) const
    {
        for (int guard = 0; guard < 4096 && r.ok; ++guard) {
            int ni = r.idx();
            if (!r.ok) return false;
            if (Name(ni) == "None") return true;
            uint8_t info = r.u8();
            int type = info & 15, sc = (info >> 4) & 7; bool arr = (info & 0x80) != 0;
            if (type == 10) r.idx();                          // a struct's name
            static const int kSz[5] = { 1, 2, 4, 12, 16 };
            int sz = sc < 5 ? kSz[sc] : sc == 5 ? r.u8() : sc == 6 ? r.u16() : r.i32();
            if (arr && type != 3) { uint8_t x = r.u8(); if (x & 0x80) r.skip((x & 0x40) ? 3 : 1); }
            if (type == 3) continue;                          // (a bool's value is the array bit)
            if (sz < 0 || !r.need((size_t)sz)) return false;
            if (fmt && type == 1 && sz == 1 && Name(ni) == "Format") *fmt = r.d[r.p];
            if (palette && type == 5 && Name(ni) == "Palette") { Rd q(r.d, r.n, r.p); *palette = q.idx(); }
            r.p += (size_t)sz;
        }
        return false;
    }
};

// ============================================================ maths (double; the old offline tools' precision)
struct V3 { double x, y, z; };
inline V3 v3(double x, double y, double z) { V3 r = { x, y, z }; return r; }
inline V3 operator+(V3 a, V3 b) { return v3(a.x + b.x, a.y + b.y, a.z + b.z); }
inline V3 operator-(V3 a, V3 b) { return v3(a.x - b.x, a.y - b.y, a.z - b.z); }
inline V3 operator*(V3 a, double s) { return v3(a.x * s, a.y * s, a.z * s); }
inline double dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline V3 cross(V3 a, V3 b) { return v3(a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x); }
inline double len(V3 a) { return sqrt(dot(a, a)); }
struct M3 { double m[9]; };                               // row-major
inline M3 QMat(const double q[4])                         // x, y, z, w
{
    double x = q[0], y = q[1], z = q[2], w = q[3];
    M3 r = { { 1 - 2 * (y * y + z * z), 2 * (x * y - z * w), 2 * (x * z + y * w),
               2 * (x * y + z * w), 1 - 2 * (x * x + z * z), 2 * (y * z - x * w),
               2 * (x * z - y * w), 2 * (y * z + x * w), 1 - 2 * (x * x + y * y) } };
    return r;
}
inline M3 operator*(const M3& a, const M3& b)
{
    M3 o;
    for (int i = 0; i < 3; ++i) for (int j = 0; j < 3; ++j) o.m[i * 3 + j] = a.m[i * 3] * b.m[j] + a.m[i * 3 + 1] * b.m[3 + j] + a.m[i * 3 + 2] * b.m[6 + j];
    return o;
}
inline V3 operator*(const M3& a, V3 v) { return v3(a.m[0] * v.x + a.m[1] * v.y + a.m[2] * v.z, a.m[3] * v.x + a.m[4] * v.y + a.m[5] * v.z, a.m[6] * v.x + a.m[7] * v.y + a.m[8] * v.z); }
inline V3 TMul(const M3& a, V3 v) { return v3(a.m[0] * v.x + a.m[3] * v.y + a.m[6] * v.z, a.m[1] * v.x + a.m[4] * v.y + a.m[7] * v.z, a.m[2] * v.x + a.m[5] * v.y + a.m[8] * v.z); }
struct Xf { M3 R; V3 t; };
inline V3 Mirror(V3 a) { return v3(a.x, -a.y, a.z); }    // the exported axes: y mirrored

// ============================================================ a skeletal mesh (this game's layout)
struct SkBone { std::string name; double q[4]; V3 pos; int parent; };   // q: as the file has it
struct SkWedge { int point; float u, v; };
struct SkTri { int w[3]; int mat, aux; uint32_t smooth; };
struct SkInfl { float w; int point, bone; };
struct SkelMesh {
    std::string name;
    std::vector<std::string> texNames;                    // the materials' textures
    std::vector<int> matTex;                              // each material's texture (index into texNames)
    std::vector<SkBone> bones;
    std::vector<V3> points;
    std::vector<SkWedge> wedges;
    std::vector<SkTri> tris;
    std::vector<SkInfl> infl;
    std::vector<std::vector<std::pair<float, int>>> pointInfl;   // per point: (weight, bone), in the file's order
    std::vector<V3> lod0Points;
    std::vector<SkWedge> lod0Wedges;
    std::vector<SkTri> lod0Tris;
    int Bone(const char* n) const { for (size_t i = 0; i < bones.size(); ++i) if (bones[i].name == n) return (int)i; return -1; }
    std::string TriTex(const SkTri& t) const
    {
        if (t.mat < 0 || t.mat >= (int)matTex.size()) return "";
        int ti = matTex[t.mat];
        return (ti >= 0 && ti < (int)texNames.size()) ? texNames[ti] : "";
    }
    std::string Lod0TriTex(const SkTri& t) const
    {
        return (t.mat >= 0 && t.mat < (int)texNames.size()) ? texNames[t.mat] : "";
    }
};
template <class F> void Arr(Rd& r, F f) { int n = r.count(); for (int i = 0; i < n && r.ok; ++i) f(); }
// a lazy array: its end (a file position), its count, its items
template <class F> void Lazy(Rd& r, int base, F f)
{
    int end = r.i32() - base; int n = r.count();
    for (int i = 0; i < n && r.ok; ++i) f();
    if (r.ok && (int)r.p != end) r.ok = false;
}
bool ReadSkelMesh(const Package& k, const char* name, SkelMesh& m)
{
    const Package::Exp* e = k.Find(name, "SkeletalMesh");
    std::vector<uint8_t> b;
    if (!e || !k.Read(*e, b)) { ALOG("Game art: no model %s in %s", name, k.path.c_str()); return false; }
    m = SkelMesh(); m.name = name;
    Rd r(b.data(), b.size());
    if (!k.SkipProps(r)) return false;
    const int base = e->off;
    r.skip(6 * 4 + 1 + 4 * 4);                                // bounding box, sphere
    int version = r.i32(); r.i32();                           // (vertex count)
    Arr(r, [&] { r.u32(); });                                 // (packed vertices)
    std::vector<int> texRefs; Arr(r, [&] { texRefs.push_back(r.idx()); });
    for (int t : texRefs) m.texNames.push_back(k.ObjName(t));
    r.skip(6 * 4 + 3 * 4);                                    // scale, origin, rotation
    Arr(r, [&] { r.u16(); });                                 // (face levels)
    Arr(r, [&] { r.skip(8); });                               // (faces)
    Arr(r, [&] { r.u16(); });                                 // (collapse wedges)
    Arr(r, [&] { r.skip(10); });                              // (wedges)
    Arr(r, [&] { r.u32(); m.matTex.push_back(r.i32()); });    // materials: flags, texture
    r.skip(6 * 4);                                            // LOD settings
    if (version >= 3) { r.i32(); r.idx(); r.skip(3 * 4 + 3 * 4 + 3 * 4 + 4 + 3 * 4); }   // impostor
    if (version >= 4) r.f32();
    if (version >= 7) r.skip(16);
    Arr(r, [&] { r.skip(12); });                              // (points 2)
    int nb = r.count(4096);
    for (int i = 0; i < nb && r.ok; ++i) {
        SkBone bn; bn.name = k.Name(r.idx()); r.u32();
        for (int j = 0; j < 4; ++j) bn.q[j] = r.f32();
        bn.pos.x = r.f32(); bn.pos.y = r.f32(); bn.pos.z = r.f32();
        r.f32(); r.skip(12); r.i32(); bn.parent = r.i32();
        m.bones.push_back(bn);
    }
    if (version >= 5) Arr(r, [&] { if (k.ver >= 151) r.i32(); r.idx(); });
    else r.idx();
    r.i32();                                                  // skeletal depth
    Arr(r, [&] { Arr(r, [&] { r.u16(); }); r.i32(); });       // weight indices
    Arr(r, [&] { r.skip(4); });                               // bone influences
    Arr(r, [&] { r.idx(); r.idx(); r.skip(64); });            // sockets
    if (version >= 6) r.i32();
    int nl = r.count(16);
    for (int l = 0; l < nl && r.ok; ++l) {                    // LOD 0 captured for modded display fallback; others skipped
        if (k.ver >= 146) r.i32();
        Arr(r, [&] { r.u32(); });
        Arr(r, [&] { r.skip(16); });
        r.i32();
        if (l == 0) {
            struct RigidSec { uint16_t mat, firstFace, totalFaces; };
            std::vector<RigidSec> rsecs;
            Arr(r, [&] {
                RigidSec rs;
                rs.mat = r.u16();
                r.skip(12);
                rs.firstFace = r.u16();
                rs.totalFaces = r.u16();
                rsecs.push_back(rs);
            });
            Arr(r, [&] { r.skip(18); });
            Arr(r, [&] { r.u16(); }); r.i32();
            Arr(r, [&] { r.u16(); }); r.i32();
            r.skip(12);
            Arr(r, [&] { r.skip(32); });
            Lazy(r, base, [&] { r.skip(8); });
            Lazy(r, base, [&] { SkWedge w; w.point = r.u16(); w.u = r.f32(); w.v = r.f32(); m.lod0Wedges.push_back(w); });
            Lazy(r, base, [&] { SkTri t; t.w[0] = r.u16(); t.w[1] = r.u16(); t.w[2] = r.u16(); t.mat = r.u8(); t.aux = r.u8(); t.smooth = 0; m.lod0Tris.push_back(t); });
            Lazy(r, base, [&] { V3 p; p.x = r.f32(); p.y = r.f32(); p.z = r.f32(); m.lod0Points.push_back(p); });
            bool lodOk = true;
            for (const SkWedge& w : m.lod0Wedges) if (w.point >= (int)m.lod0Points.size()) { lodOk = false; break; }
            for (const SkTri& t : m.lod0Tris)
                for (int j = 0; j < 3; ++j) if (t.w[j] >= (int)m.lod0Wedges.size()) { lodOk = false; break; }
            if (lodOk) {
                for (const RigidSec& rs : rsecs) {
                    int endF = (int)rs.firstFace + (int)rs.totalFaces;
                    if (endF > (int)m.lod0Tris.size()) endF = (int)m.lod0Tris.size();
                    for (int fi = (int)rs.firstFace; fi < endF; ++fi) m.lod0Tris[fi].mat = rs.mat;
                }
            } else {
                m.lod0Points.clear(); m.lod0Wedges.clear(); m.lod0Tris.clear();
            }
        } else {
            Arr(r, [&] { r.skip(18); }); Arr(r, [&] { r.skip(18); });
            Arr(r, [&] { r.u16(); }); r.i32();
            Arr(r, [&] { r.u16(); }); r.i32();
            r.skip(12);
            Arr(r, [&] { r.skip(32); });
            Lazy(r, base, [&] { r.skip(8); });
            Lazy(r, base, [&] { r.skip(10); });
            Lazy(r, base, [&] { r.skip(8); });
            Lazy(r, base, [&] { r.skip(12); });
        }
        r.skip(24);
    }
    if (version < 5) r.i32();
    // the base model
    Lazy(r, base, [&] { V3 p; p.x = r.f32(); p.y = r.f32(); p.z = r.f32(); m.points.push_back(p); });
    Lazy(r, base, [&] { SkWedge w; w.point = r.u16(); w.u = r.f32(); w.v = r.f32(); m.wedges.push_back(w); });
    Lazy(r, base, [&] { SkTri t; t.w[0] = r.u16(); t.w[1] = r.u16(); t.w[2] = r.u16(); t.mat = r.u8(); t.aux = r.u8(); t.smooth = r.u32(); m.tris.push_back(t); });
    Lazy(r, base, [&] { SkInfl f; f.w = r.f32(); f.point = r.u16(); f.bone = r.u16(); m.infl.push_back(f); });
    if (!r.ok) { ALOG("Game art: model %s couldn't be read", name); return false; }
    for (const SkWedge& w : m.wedges) if (w.point >= (int)m.points.size()) return false;
    for (const SkTri& t : m.tris) for (int j = 0; j < 3; ++j) if (t.w[j] >= (int)m.wedges.size()) return false;
    m.pointInfl.assign(m.points.size(), {});
    for (const SkInfl& f : m.infl) {
        if (f.point >= (int)m.points.size() || f.bone >= (int)m.bones.size()) return false;
        m.pointInfl[f.point].push_back(std::make_pair(f.w, f.bone));
    }
    return true;
}
// The bind pose: each bone's place in the model. (This game stores the root's rotation the other way round.)
std::vector<Xf> BindPose(const SkelMesh& m)
{
    std::vector<Xf> G(m.bones.size());
    for (size_t i = 0; i < m.bones.size(); ++i) {
        const SkBone& b = m.bones[i];
        double q[4] = { b.q[0], b.q[1], b.q[2], b.q[3] };
        if (i == 0) { q[0] = -q[0]; q[1] = -q[1]; q[2] = -q[2]; }
        M3 R = QMat(q);
        if (b.parent >= 0 && i > 0 && b.parent < (int)i) { G[i].R = G[b.parent].R * R; G[i].t = G[b.parent].t + G[b.parent].R * b.pos; }
        else { G[i].R = R; G[i].t = b.pos; }
    }
    return G;
}

// ============================================================ an animation (one key of one sequence)
// Its keys' rotations: three 16-bit numbers, the lowest bits saying which component was left out and its sign.
void KeyQuat(uint16_t x, uint16_t y, uint16_t z, double q[4])
{
    const double s = 0.70710678118 / 32767;
    double A = (int16_t)(x & 0xFFFE) * s, B = (int16_t)(y & 0xFFFE) * s, C = (int16_t)(z & 0xFFFE) * s;
    double t = 1.0 - (A * A + B * B + C * C);
    double D = sqrt(t > 0 ? t : 0);
    if (z & 1) D = -D;
    if (y & 1) {
        if (x & 1) { q[0] = D; q[1] = A; q[2] = B; q[3] = C; }
        else       { q[0] = C; q[1] = D; q[2] = A; q[3] = B; }
    } else {
        if (x & 1) { q[0] = B; q[1] = C; q[2] = D; q[3] = A; }
        else       { q[0] = A; q[1] = B; q[2] = C; q[3] = D; }
    }
}
struct AnimKey { bool hasRot = false, hasPos = false; double q[4]; V3 pos; };
// The bones' first keys in sequence `seq` of animation set `set`, by bone name.
bool ReadAnimKey(const Package& k, const char* set, const char* seq, int key, std::map<std::string, AnimKey>& out)
{
    const Package::Exp* e = k.Find(set, "MeshAnimation");
    std::vector<uint8_t> b;
    if (!e || !k.Read(*e, b)) { ALOG("Game art: no animations %s", set); return false; }
    Rd r(b.data(), b.size());
    if (!k.SkipProps(r)) return false;
    r.i32();
    std::vector<std::string> bones;
    int nb = r.count(4096);
    for (int i = 0; i < nb && r.ok; ++i) { bones.push_back(k.Name(r.idx())); r.u32(); r.i32(); }
    int ns = r.count(4096);
    bool found = false;
    for (int s = 0; s < ns && r.ok; ++s) {
        if (k.ver >= 115) r.f32();
        std::string name = k.Name(r.idx());
        Arr(r, [&] { r.idx(); });                             // groups
        r.i32(); r.i32();                                     // start, frames
        Arr(r, [&] { r.f32(); r.idx(); r.idx(); });           // notifies
        r.f32(); r.i32(); r.f32(); r.u8();
        if (k.ver >= 144) r.f32();
        r.i32(); r.i32();
        if (k.ver >= 143) r.i32();
        int nt = r.count(4096);
        bool want = name == seq;
        for (int t = 0; t < nt && r.ok; ++t) {
            float ps = r.f32();
            AnimKey ak;
            int np = r.count();
            for (int i = 0; i < np && r.ok; ++i) {
                int16_t a = r.i16(), bb = r.i16(), c = r.i16();
                if (i == (key < np ? key : np - 1)) { ak.hasPos = true; ak.pos = v3(a * ps / 32767.0, bb * ps / 32767.0, c * ps / 32767.0); }
            }
            int nq = r.count();
            for (int i = 0; i < nq && r.ok; ++i) {
                uint16_t a = r.u16(), bb = r.u16(), c = r.u16();
                if (i == (key < nq ? key : nq - 1)) { ak.hasRot = true; KeyQuat(a, bb, c, ak.q); }
            }
            Arr(r, [&] { r.u8(); });                          // key times
            if (want && t < (int)bones.size()) out[bones[t]] = ak;
        }
        if (want) { found = true; break; }
    }
    if (!r.ok || !found) { ALOG("Game art: no sequence %s in %s", seq, set); return false; }
    return true;
}
// The bones' rotations `frame` frames into sequence `seq` (each key lasts as many frames as its time says; between two
// keys the turn goes the short way round, at an even rate).
void QSlerp(const double a[4], const double b0[4], double t, double o[4])
{
    double b[4] = { b0[0], b0[1], b0[2], b0[3] };
    double d = a[0] * b[0] + a[1] * b[1] + a[2] * b[2] + a[3] * b[3];
    if (d < 0) { d = -d; for (int i = 0; i < 4; ++i) b[i] = -b[i]; }
    double ka = 1 - t, kb = t;
    if (d < 1.0 - 1e-12) { double th = acos(d), s = sin(th); ka = sin((1 - t) * th) / s; kb = sin(t * th) / s; }
    double l = 0;
    for (int i = 0; i < 4; ++i) { o[i] = ka * a[i] + kb * b[i]; l += o[i] * o[i]; }
    l = 1.0 / sqrt(l); for (int i = 0; i < 4; ++i) o[i] *= l;
}
bool ReadAnimFrame(const Package& k, const char* set, const char* seq, int frame, std::map<std::string, AnimKey>& out)
{
    const Package::Exp* e = k.Find(set, "MeshAnimation");
    std::vector<uint8_t> b;
    if (!e || !k.Read(*e, b)) { ALOG("Game art: no animations %s", set); return false; }
    Rd r(b.data(), b.size());
    if (!k.SkipProps(r)) return false;
    r.i32();
    std::vector<std::string> bones;
    int nb = r.count(4096);
    for (int i = 0; i < nb && r.ok; ++i) { bones.push_back(k.Name(r.idx())); r.u32(); r.i32(); }
    int ns = r.count(4096);
    bool found = false;
    for (int s = 0; s < ns && r.ok && !found; ++s) {
        if (k.ver >= 115) r.f32();
        std::string name = k.Name(r.idx());
        Arr(r, [&] { r.idx(); });
        r.i32(); r.i32();
        Arr(r, [&] { r.f32(); r.idx(); r.idx(); });
        r.f32(); r.i32(); r.f32(); r.u8();
        if (k.ver >= 144) r.f32();
        r.i32(); r.i32();
        if (k.ver >= 143) r.i32();
        int nt = r.count(4096);
        found = name == seq;
        for (int t = 0; t < nt && r.ok; ++t) {
            r.f32();
            Arr(r, [&] { r.skip(6); });                       // (places)
            std::vector<std::array<double, 4>> q;
            int nq = r.count();
            for (int i = 0; i < nq && r.ok; ++i) { uint16_t a = r.u16(), bb = r.u16(), c = r.u16(); std::array<double, 4> x; KeyQuat(a, bb, c, x.data()); q.push_back(x); }
            std::vector<int> tm; Arr(r, [&] { tm.push_back(r.u8()); });
            if (!found || t >= (int)bones.size() || q.empty()) continue;
            AnimKey ak; ak.hasRot = true;
            int at = 0, i = 0;
            for (; i + 1 < (int)q.size(); ++i) {
                int len = i < (int)tm.size() ? tm[i] : 1;
                if (frame < at + len && len > 0) break;
                at += len;
            }
            if (i + 1 < (int)q.size()) QSlerp(q[i].data(), q[i + 1].data(), (double)(frame - at) / (i < (int)tm.size() && tm[i] > 0 ? tm[i] : 1), ak.q);
            else memcpy(ak.q, q.back().data(), sizeof(ak.q));
            out[bones[t]] = ak;
        }
    }
    if (!r.ok || !found) { ALOG("Game art: no sequence %s in %s", seq, set); return false; }
    return true;
}
// The model posed by those keys (the root stays as it is bound).
std::vector<Xf> Posed(const SkelMesh& m, const std::map<std::string, AnimKey>& keys)
{
    std::vector<Xf> G(m.bones.size());
    for (size_t i = 0; i < m.bones.size(); ++i) {
        const SkBone& b = m.bones[i];
        double q[4] = { b.q[0], b.q[1], b.q[2], b.q[3] };
        if (i == 0) { q[0] = -q[0]; q[1] = -q[1]; q[2] = -q[2]; }
        V3 t = b.pos;
        if (i > 0) {
            auto it = keys.find(b.name);
            if (it != keys.end()) {
                if (it->second.hasRot) memcpy(q, it->second.q, sizeof(q));
                if (it->second.hasPos) t = it->second.pos;
            }
        }
        M3 R = QMat(q);
        if (b.parent >= 0 && i > 0 && b.parent < (int)i) { G[i].R = G[b.parent].R * R; G[i].t = G[b.parent].t + G[b.parent].R * t; }
        else { G[i].R = R; G[i].t = t; }
    }
    return G;
}
// A point skinned from the bind pose to pose P.
V3 Skin(const SkelMesh& m, const std::vector<Xf>& B, const std::vector<Xf>& P, int point)
{
    V3 acc = v3(0, 0, 0), x = m.points[point];
    for (const auto& f : m.pointInfl[point])
        acc = acc + (P[f.second].R * TMul(B[f.second].R, x - B[f.second].t) + P[f.second].t) * f.first;
    return acc;
}
// In a bone's frame, exported axes (y mirrored)
V3 InFrame(const Xf& f, V3 p) { return Mirror(TMul(f.R, p - f.t)); }
// Does every influence on that point come from these bones?
template <class P> bool AllBones(const SkelMesh& m, int point, P ok)
{
    for (const auto& f : m.pointInfl[point]) if (!ok(m.bones[f.second].name)) return false;
    return true;
}

// ============================================================ a static mesh
// (each section: one material, drawn on its own - its triangles, from its first index)
struct StaticMesh { struct Sec { int first, nTris; }; std::vector<Sec> sec; std::vector<V3> pos, nrm; std::vector<float> uv; std::vector<int> idx; V3 lo, hi; };
bool ReadStaticMesh(const Package& k, const char* name, StaticMesh& m)
{
    const Package::Exp* e = k.Find(name, "StaticMesh");
    std::vector<uint8_t> b;
    if (!e || !k.Read(*e, b)) { ALOG("Game art: no model %s in %s", name, k.path.c_str()); return false; }
    m = StaticMesh();
    Rd r(b.data(), b.size());
    if (!k.SkipProps(r)) return false;
    r.skip(6 * 4 + 1 + 4 * 4);                                // (the primitive's box and sphere)
    Arr(r, [&] { r.i32(); StaticMesh::Sec s; s.first = r.u16(); r.u16(); r.u16(); s.nTris = r.u16(); r.u16(); m.sec.push_back(s); });
    m.lo.x = r.f32(); m.lo.y = r.f32(); m.lo.z = r.f32(); m.hi.x = r.f32(); m.hi.y = r.f32(); m.hi.z = r.f32(); r.u8();
    Arr(r, [&] { V3 p, n; p.x = r.f32(); p.y = r.f32(); p.z = r.f32(); n.x = r.f32(); n.y = r.f32(); n.z = r.f32(); m.pos.push_back(p); m.nrm.push_back(n); });
    r.i32();
    if (k.ver >= 155) r.i32();
    if (k.ver >= 149) r.i32();
    Arr(r, [&] { r.u32(); }); r.i32();                        // colours
    Arr(r, [&] { r.u32(); }); r.i32();                        // alphas
    int nuv = r.count(8);
    for (int s = 0; s < nuv && r.ok; ++s) {
        Arr(r, [&] { float u = r.f32(), v = r.f32(); if (s == 0) { m.uv.push_back(u); m.uv.push_back(v); } });
        r.i32(); r.i32();
    }
    Arr(r, [&] { m.idx.push_back(r.u16()); }); r.i32();
    if (!r.ok || m.uv.size() != m.pos.size() * 2 || m.idx.size() % 3) { ALOG("Game art: model %s couldn't be read", name); return false; }
    for (int i : m.idx) if (i >= (int)m.pos.size()) return false;
    for (const StaticMesh::Sec& sc : m.sec) if (sc.first % 3 || sc.first + sc.nTris * 3 > (int)m.idx.size()) return false;
    return true;
}

// ============================================================ a texture's top mipmap (8-bit R, G, B, A)
struct Image { int w = 0, h = 0; std::vector<uint8_t> px; const uint8_t* at(int x, int y) const { return &px[((size_t)y * w + x) * 4]; } };
// DXT: the two end colours widened by repeating their top bits, the ones between them rounded down.
void Expand565(uint16_t c, int o[3])
{
    int r = (c >> 11) & 31, g = (c >> 5) & 63, b = c & 31;
    o[0] = (r << 3) | (r >> 2); o[1] = (g << 2) | (g >> 4); o[2] = (b << 3) | (b >> 2);
}
bool DecodeTex(int fmt, int w, int h, const uint8_t* s, size_t n, Image& img)
{
    img.w = w; img.h = h; img.px.assign((size_t)w * h * 4, 0);
    if (fmt == 5) {                                           // 32-bit: B, G, R, A
        if (n < (size_t)w * h * 4) return false;
        for (int i = 0; i < w * h; ++i) { img.px[i * 4] = s[i * 4 + 2]; img.px[i * 4 + 1] = s[i * 4 + 1]; img.px[i * 4 + 2] = s[i * 4]; img.px[i * 4 + 3] = s[i * 4 + 3]; }
        return true;
    }
    if (fmt == 4 || fmt == 9) {                               // (v170) 24-bit: B, G, R; 8-bit grey
        const int bpp = fmt == 4 ? 3 : 1;
        if (n < (size_t)w * h * bpp) return false;
        for (int i = 0; i < w * h; ++i) {
            const uint8_t* p = s + (size_t)i * bpp; uint8_t* o = &img.px[(size_t)i * 4];
            o[0] = p[bpp - 1]; o[1] = p[bpp / 2]; o[2] = p[0]; o[3] = 255;
        }
        return true;
    }
    if (fmt != 3 && fmt != 7 && fmt != 8) return false;       // DXT1, DXT3, DXT5
    int bs = fmt == 3 ? 8 : 16, bw = (w + 3) / 4, bh = (h + 3) / 4;
    if (n < (size_t)bw * bh * bs) return false;
    for (int by = 0; by < bh; ++by)
        for (int bx = 0; bx < bw; ++bx) {
            const uint8_t* blk = s + ((size_t)by * bw + bx) * bs;
            const uint8_t* col = fmt == 3 ? blk : blk + 8;
            uint16_t c0 = (uint16_t)(col[0] | (col[1] << 8)), c1 = (uint16_t)(col[2] | (col[3] << 8));
            int pal[4][4];
            Expand565(c0, pal[0]); Expand565(c1, pal[1]);
            bool four = fmt != 3 || c0 > c1;
            for (int k = 0; k < 3; ++k) {
                if (four) { pal[2][k] = (2 * pal[0][k] + pal[1][k]) / 3; pal[3][k] = (pal[0][k] + 2 * pal[1][k]) / 3; }
                else { pal[2][k] = (pal[0][k] + pal[1][k]) / 2; pal[3][k] = 0; }
            }
            pal[0][3] = pal[1][3] = pal[2][3] = 255; pal[3][3] = (fmt == 3 && !four) ? 0 : 255;
            uint32_t idx = col[4] | (col[5] << 8) | (col[6] << 16) | ((uint32_t)col[7] << 24);
            int al[8] = {}; uint64_t abits = 0;
            if (fmt == 8) {
                al[0] = blk[0]; al[1] = blk[1];
                for (int i = 0; i < 6; ++i) abits |= (uint64_t)blk[2 + i] << (8 * i);
                if (al[0] > al[1]) for (int i = 1; i <= 6; ++i) al[1 + i] = ((7 - i) * al[0] + i * al[1]) / 7;
                else { for (int i = 1; i <= 4; ++i) al[1 + i] = ((5 - i) * al[0] + i * al[1]) / 5; al[6] = 0; al[7] = 255; }
            }
            for (int i = 0; i < 16; ++i) {
                int x = bx * 4 + (i & 3), y = by * 4 + (i >> 2);
                if (x >= w || y >= h) continue;
                uint8_t* o = &img.px[((size_t)y * w + x) * 4];
                const int* c = pal[(idx >> (2 * i)) & 3];
                o[0] = (uint8_t)c[0]; o[1] = (uint8_t)c[1]; o[2] = (uint8_t)c[2];
                if (fmt == 3) o[3] = (uint8_t)c[3];
                else if (fmt == 7) o[3] = (uint8_t)(((blk[i / 2] >> ((i & 1) * 4)) & 15) * 17);
                else o[3] = (uint8_t)al[(abits >> (3 * i)) & 7];
            }
        }
    return true;
}
// (v170) A huge picture (a pack's, with no smaller mips), shrunk f times each way as it's decoded, a strip at a time: 8192 x
// 8192 would be 256 MB in one piece, in a game with 2 GB for everything.
bool DecodeShrunk(int fmt, int w, int h, const uint8_t* s, size_t n, int f, Image& img)
{
    const size_t row = fmt == 3 ? (size_t)((w + 3) / 4) * 8 : (fmt == 7 || fmt == 8) ? (size_t)((w + 3) / 4) * 16 :   // (four rows' bytes)
                       (size_t)w * 4 * (fmt == 5 ? 4 : fmt == 4 ? 3 : 1);
    if (f < 2 || f > 16 || w % f || h % f || h % 16) return false;
    Image out; out.w = w / f; out.h = h / f; out.px.resize((size_t)out.w * out.h * 4);
    Image st;
    for (int y = 0; y < h; y += 16) {
        const size_t at = (size_t)(y / 4) * row;
        if (at >= n || !DecodeTex(fmt, w, 16, s + at, n - at, st)) return false;
        for (int oy = 0; oy < 16 / f; ++oy)
            for (int ox = 0; ox < out.w; ++ox)
                for (int c = 0; c < 4; ++c) {
                    int sum = 0;
                    for (int dy = 0; dy < f; ++dy) for (int dx = 0; dx < f; ++dx) sum += st.at(ox * f + dx, oy * f + dy)[c];
                    out.px[((size_t)(y / f + oy) * out.w + ox) * 4 + c] = (uint8_t)((sum + f * f / 2) / (f * f));
                }
    }
    img = std::move(out);
    return true;
}
// (v170) An 8-bit texture's palette (an object of its own in the package: 256 colours, R, G, B, A).
bool ReadPalette(const Package& k, int ref, uint8_t pal[256][4])
{
    std::vector<uint8_t> b;
    if (ref <= 0 || ref > (int)k.exps.size() || !k.Read(k.exps[ref - 1], b)) return false;
    Rd r(b.data(), b.size());
    if (!k.SkipProps(r)) return false;
    const int c = r.count(256);
    memset(pal, 0, 256 * 4);
    for (int i = 0; i < c && r.ok; ++i) for (int j = 0; j < 4; ++j) pal[i][j] = r.u8();
    return r.ok && c > 0;
}
Image PilLanczos(const Image& src, int x0, int y0, int w, int h, int dw, int dh);
// The texture at the size RCVR's recipes were made for (rw x rh), whatever size it has in this copy of the game (v165): a
// texture pack (the SWRC Remaster, for one) has the same picture two or more times bigger, and it used to be turned down
// for its size - the glove with it, and the body's own hands. A smaller mip of it that's the right size is taken as it is;
// otherwise the smallest one that's no smaller is shrunk. rw = 0: as it comes, but no bigger than it needs to be
// (kFreeTex). A texture of the game's own size is read as it always was, to the pixel.
const int kFreeTex = 1024;
Image Resized(Image& src, int dw, int dh)
{
    while (src.w >= dw * 4 && src.h >= dh * 4 && !(src.w & 1) && !(src.h & 1)) {   // a big one: halved in place first (memory)
        const int w = src.w / 2, h = src.h / 2;
        for (int y = 0; y < h; ++y) for (int x = 0; x < w; ++x) for (int c = 0; c < 4; ++c)
            src.px[((size_t)y * w + x) * 4 + c] = (uint8_t)((src.at(x * 2, y * 2)[c] + src.at(x * 2 + 1, y * 2)[c] +
                                                            src.at(x * 2, y * 2 + 1)[c] + src.at(x * 2 + 1, y * 2 + 1)[c] + 2) / 4);
        src.w = w; src.h = h;                                 // (written behind what's still to be read: in order)
    }
    src.px.resize((size_t)src.w * src.h * 4);
    Image a = src;                                            // (PilLanczos has no alpha: a second pass for it)
    for (size_t i = 0; i + 3 < a.px.size(); i += 4) a.px[i] = a.px[i + 3];
    Image out = PilLanczos(src, 0, 0, src.w, src.h, dw, dh);
    const Image al = PilLanczos(a, 0, 0, a.w, a.h, dw, dh);
    for (size_t i = 0; i + 3 < out.px.size(); i += 4) out.px[i + 3] = al.px[i];
    return out;
}
bool ReadTexture(const Package& k, const char* group, const char* name, Image& img, int rw = 0, int rh = 0)
{
    const Package::Exp* e = k.Find(name, "Texture", group);
    std::vector<uint8_t> b;
    if (!e || !k.Read(*e, b)) { ALOG("Game art: no texture %s.%s in %s", group, name, k.path.c_str()); return false; }
    Rd r(b.data(), b.size());
    int fmt = -1, palRef = 0;
    if (!k.SkipProps(r, &fmt, &palRef)) { ALOG("Game art: texture %s.%s's properties can't be read", group, name); return false; }
    if (fmt < 0) fmt = 0;                                     // (left at its default: 8 bits and a palette)
    int mips = r.count(16);
    if (mips < 1) { ALOG("Game art: texture %s.%s has no picture in it", group, name); return false; }
    const uint8_t* data = nullptr; int n = 0, w = 0, h = 0, w0 = 0, h0 = 0;
    for (int m = 0; m < mips; ++m) {
        if (k.ver >= 63) r.i32();                             // (the lazy array's end)
        const int cn = r.count(128 * 1024 * 1024);
        if (!r.need((size_t)cn)) break;
        const uint8_t* cd = r.d + r.p; r.p += (size_t)cn;
        const int cw = r.i32(), ch = r.i32();
        r.skip(2);                                            // (their logarithms)
        if (!data) {                                          // (v170: the first one that's there)
            if (cn <= 0) continue;
            if (cw <= 0 || ch <= 0 || cw > 16384 || ch > 16384) break;
            w0 = cw; h0 = ch;
        } else {
            // the next one: half the size, and still no smaller than wanted (else the last one it is)
            if (!r.ok || cn <= 0 || cw != (w > 1 ? w / 2 : 1) || ch != (h > 1 ? h / 2 : 1)) break;
            if (cw < (rw ? rw : kFreeTex) || ch < (rh ? rh : kFreeTex)) break;
        }
        data = cd; n = cn; w = cw; h = ch;
        if (rw ? (w == rw && h == rh) : (w <= kFreeTex && h <= kFreeTex)) break;
    }
    std::vector<uint8_t> wide;
    uint8_t pal[256][4];
    if (data && fmt == 0 && n >= (long long)w * h && (long long)w * h <= 4096LL * 4096 && ReadPalette(k, palRef, pal)) {   // (to 32-bit)
        wide.resize((size_t)w * h * 4);
        for (int i = 0; i < w * h; ++i) { const uint8_t* c = pal[data[i]]; wide[i * 4] = c[2]; wide[i * 4 + 1] = c[1]; wide[i * 4 + 2] = c[0]; wide[i * 4 + 3] = c[3]; }
        data = wide.data(); n = (int)wide.size(); fmt = 5;
    }
    int f = 1;
    while (f < 16 && (w / f > 2048 || h / f > 2048) && w / f / 2 >= (rw ? rw : 1) && h / f / 2 >= (rh ? rh : 1)) f *= 2;
    bool got = false;
    if (data && f > 1 && DecodeShrunk(fmt, w, h, data, (size_t)n, f, img)) { got = true; w = img.w; h = img.h; }
    else if (data && w <= 4096 && h <= 4096) got = DecodeTex(fmt, w, h, data, (size_t)n, img);
    if (!got) {
        ALOG("Game art: texture %s.%s couldn't be decoded (%dx%d, format %d)", group, name, w0, h0, fmt); return false;
    }
    if (rw && (w != rw || h != rh)) img = Resized(img, rw, rh);
    if (rw && (w0 != rw || h0 != rh))
        ALOG("Game art: texture %s.%s is %dx%d here (the game's own is %dx%d: a texture pack?) - used at the game's size", group, name, w0, h0, rw, rh);
    return true;
}
inline unsigned int ARGB(int r, int g, int b, int a) { return ((unsigned)a << 24) | ((unsigned)r << 16) | ((unsigned)g << 8) | (unsigned)b; }

// ---- Pillow's Lanczos resize (Resample.c), to the bit: two passes, horizontal then vertical, 22-bit fixed point
const int kPrecisionBits = 32 - 8 - 2;
double Sinc(double x) { if (x == 0.0) return 1.0; x = x * 3.14159265358979323846; return sin(x) / x; }
double Lanczos(double x) { return (-3.0 <= x && x < 3.0) ? Sinc(x) * Sinc(x / 3) : 0.0; }
int Clip8(int in) { int v = in >> kPrecisionBits; return v < 0 ? 0 : v > 255 ? 255 : v; }
int PilCoeffs(int inSize, float in0, float in1, int outSize, std::vector<int>& bounds, std::vector<int>& kk)
{
    double scale = (double)(in1 - in0) / outSize, filterscale = scale < 1.0 ? 1.0 : scale;
    double support = 3.0 * filterscale;
    int ksize = (int)ceil(support) * 2 + 1;
    std::vector<double> pre((size_t)outSize * ksize, 0.0);
    bounds.assign((size_t)outSize * 2, 0);
    for (int xx = 0; xx < outSize; ++xx) {
        double center = in0 + (xx + 0.5) * scale, ww = 0.0, ss = 1.0 / filterscale;
        int xmin = (int)(center - support + 0.5); if (xmin < 0) xmin = 0;
        int xmax = (int)(center + support + 0.5); if (xmax > inSize) xmax = inSize;
        xmax -= xmin;
        double* k = &pre[(size_t)xx * ksize];
        for (int x = 0; x < xmax; ++x) { double w = Lanczos((x + xmin - center + 0.5) * ss); k[x] = w; ww += w; }
        for (int x = 0; x < xmax; ++x) if (ww != 0.0) k[x] /= ww;
        bounds[xx * 2] = xmin; bounds[xx * 2 + 1] = xmax;
    }
    kk.resize(pre.size());
    for (size_t i = 0; i < pre.size(); ++i)
        kk[i] = pre[i] < 0 ? (int)(-0.5 + pre[i] * (1 << kPrecisionBits)) : (int)(0.5 + pre[i] * (1 << kPrecisionBits));
    return ksize;
}
// The RGB of a w x h piece of `src` at (x0, y0), shrunk or stretched to dw x dh (as Image.crop(...).resize(..., LANCZOS)).
Image PilLanczos(const Image& src, int x0, int y0, int w, int h, int dw, int dh)
{
    std::vector<int> bh, kh, bv, kv;
    int ksh = PilCoeffs(w, 0.0f, (float)w, dw, bh, kh), ksv = PilCoeffs(h, 0.0f, (float)h, dh, bv, kv);
    std::vector<uint8_t> tmp((size_t)dw * h * 4);
    for (int y = 0; y < h; ++y)
        for (int xx = 0; xx < dw; ++xx) {
            int xmin = bh[xx * 2], xmax = bh[xx * 2 + 1]; const int* k = &kh[(size_t)xx * ksh];
            for (int c = 0; c < 3; ++c) {
                int ss = 1 << (kPrecisionBits - 1);
                for (int x = 0; x < xmax; ++x) ss += src.at(x0 + x + xmin, y0 + y)[c] * k[x];
                tmp[((size_t)y * dw + xx) * 4 + c] = (uint8_t)Clip8(ss);
            }
        }
    Image out; out.w = dw; out.h = dh; out.px.assign((size_t)dw * dh * 4, 255);
    for (int yy = 0; yy < dh; ++yy) {
        int ymin = bv[yy * 2], ymax = bv[yy * 2 + 1]; const int* k = &kv[(size_t)yy * ksv];
        for (int xx = 0; xx < dw; ++xx)
            for (int c = 0; c < 3; ++c) {
                int ss = 1 << (kPrecisionBits - 1);
                for (int y = 0; y < ymax; ++y) ss += tmp[((size_t)(y + ymin) * dw + xx) * 4 + c] * k[y];
                out.px[((size_t)yy * dw + xx) * 4 + c] = (uint8_t)Clip8(ss);
            }
    }
    return out;
}

// ============================================================ normals
// Each corner's normal: the faces' normals summed where the corners share a place (`key`), each face by its area
// (or as a unit vector), only faces turned less than `crease` (a cosine; < -1: all) from the corner's own face.
// A face's normal is -(b - a) x (c - a): the way out, for the exported (mirrored) corner order.
void CornerNormals(const std::vector<V3>& P, const std::vector<uint64_t>& key, double crease, bool area, std::vector<V3>& N)
{
    size_t nt = P.size() / 3;
    std::vector<V3> fn(nt), fu(nt);
    for (size_t f = 0; f < nt; ++f) {
        fn[f] = cross(P[f * 3 + 1] - P[f * 3], P[f * 3 + 2] - P[f * 3]) * -1.0;
        double l = len(fn[f]); fu[f] = fn[f] * (1.0 / (l > 1e-20 ? l : 1e-20));
    }
    std::map<uint64_t, std::vector<int>> at;                  // the corners at each place
    for (size_t i = 0; i < P.size(); ++i) at[key[i]].push_back((int)i);
    N.assign(P.size(), v3(0, 0, 0));
    for (size_t i = 0; i < P.size(); ++i) {
        size_t f = i / 3; V3 acc = v3(0, 0, 0);
        for (int j : at[key[i]]) {
            size_t g = (size_t)j / 3;
            if (crease >= -1.0 && dot(fu[f], fu[g]) < crease) continue;
            acc = acc + (area ? fn[g] : fu[g]);
        }
        double l = len(acc); N[i] = acc * (1.0 / (l > 1e-20 ? l : 1e-20));
    }
}
// Flat: each face's own normal - turned to face away from the middle of the whole (`outward`: the cells' faces).
void FlatNormals(const std::vector<V3>& P, std::vector<V3>& N, bool outward = false)
{
    N.resize(P.size());
    V3 mid = v3(0, 0, 0);
    for (const V3& p : P) mid = mid + p;
    if (!P.empty()) mid = mid * (1.0 / P.size());
    for (size_t f = 0; f * 3 < P.size(); ++f) {
        V3 n = cross(P[f * 3 + 1] - P[f * 3], P[f * 3 + 2] - P[f * 3]) * -1.0;
        double l = len(n); n = n * (1.0 / (l > 1e-20 ? l : 1e-20));
        V3 c = (P[f * 3] + P[f * 3 + 1] + P[f * 3 + 2]) * (1.0 / 3);
        if (outward && dot(n, c - mid) < 0) n = n * -1.0;
        N[f * 3] = N[f * 3 + 1] = N[f * 3 + 2] = n;
    }
}
// A place, to the thousandth (as the corners were matched up when RCVR's pieces were first made).
uint64_t PlaceKey(V3 p, double scale = 1000.0)
{
    auto q = [&](double v) { return (uint64_t)(uint32_t)(int32_t)nearbyint(v * scale) & 0x1FFFFF; };
    return (q(p.x) << 42) | (q(p.y) << 21) | q(p.z);
}
void Put3(float o[3], V3 v) { o[0] = (float)v.x; o[1] = (float)v.y; o[2] = (float)v.z; }

// ============================================================ the pieces
const char* const kGloveBones[kHandBones] = { "wrist_L", "thumb_L1", "thumb_L2", "thumb_L3", "index_L1", "index_L2", "index_L3",
    "middle_L1", "middle_L2", "middle_L3", "ring_L1", "ring_L2", "ring_L3", "pinky_L1", "pinky_L2", "pinky_L3" };
const int kGloveParent[kHandBones] = { -1, 0, 1, 2, 0, 4, 5, 0, 7, 8, 0, 10, 11, 0, 13, 14 };

// An indexed mesh from triangles of a skeletal mesh: one vertex per wedge, the corners in the exported order
// (the mirror turns each triangle over: its first two corners swapped), smooth normals (by place, by area).
struct Built { std::vector<int> wedge; std::vector<V3> pos, nrm; std::vector<int> index; };
template <class PosF> void BuildIndexed(const SkelMesh& m, const std::vector<int>& tris, PosF pos, Built& out)
{
    out = Built();
    std::map<int, int> vOf;
    std::vector<V3> P; std::vector<uint64_t> K; std::vector<int> cornerV;
    for (int t : tris)
        for (int j : { 1, 0, 2 }) {
            int w = m.tris[t].w[j];
            auto it = vOf.find(w);
            int v;
            if (it == vOf.end()) { v = (int)out.wedge.size(); vOf[w] = v; out.wedge.push_back(w); out.pos.push_back(pos(m.wedges[w].point)); }
            else v = it->second;
            out.index.push_back(v); P.push_back(out.pos[v]); K.push_back(PlaceKey(out.pos[v])); cornerV.push_back(v);
        }
    std::vector<V3> N; CornerNormals(P, K, -2.0, true, N);
    out.nrm.assign(out.pos.size(), v3(0, 0, 1));
    for (size_t i = 0; i < cornerV.size(); ++i) out.nrm[cornerV[i]] = N[i];   // (every corner of a vertex has the same)
}

// ---- the glove, its bones and texture, and the knife (HudArmsHands)
// The commando's left hand, as the full body's own hands use it too (ue2.cpp): each bone's place in its parent and its
// turn there (exported axes: y mirrored - a place's y negated, a turn's y and w), open as the model is bound, closed
// as the DC-17m arms' melee loop has it 21 frames in (the fist at the punch); and the glove's frame in the wrist: x
// towards the middle knuckle, y towards the pinky's knuckle from the index finger's, z the back of the hand, its
// middle half way to the middle knuckle.
struct HandPoses { V3 lp[kHandBones]; double open[kHandBones][4], close[kHandBones][4]; M3 WR; V3 WT; };
inline void MirQ(const double q[4], double o[4]) { o[0] = q[0]; o[1] = -q[1]; o[2] = q[2]; o[3] = -q[3]; }
bool ReadHandPoses(const Package& anim, const SkelMesh& m, HandPoses& h)
{
    std::map<std::string, AnimKey> fist;
    if (!ReadAnimFrame(anim, "HudArmsDC17mSet", "MeleeAttackLoop", 21, fist)) return false;
    for (int i = 0; i < kHandBones; ++i) {
        int b = m.Bone(kGloveBones[i]);
        if (b < 0) return false;
        int par = m.bones[b].parent;
        if (i > 0 && (par < 0 || par >= (int)m.bones.size() || m.bones[par].name != kGloveBones[kGloveParent[i]])) return false;
        h.lp[i] = Mirror(m.bones[b].pos);
        if (i == 0) {
            static const double q0[4] = { 0, 0, 0, -1 };
            memcpy(h.open[0], q0, sizeof(q0)); memcpy(h.close[0], q0, sizeof(q0));
            continue;
        }
        MirQ(m.bones[b].q, h.open[i]);
        auto f = fist.find(kGloveBones[i]);
        if (f == fist.end() || !f->second.hasRot) return false;
        MirQ(f->second.q, h.close[i]);
    }
    V3 X = h.lp[7], Y = h.lp[13] - h.lp[4];                  // the middle, pinky and index fingers' knuckles
    double lx = len(X);
    if (lx < 1e-6) return false;
    X = X * (1.0 / lx);
    Y = Y - X * dot(Y, X);
    if (len(Y) < 1e-6) return false;
    Y = Y * (1.0 / len(Y));
    V3 Z = cross(X, Y);
    M3 WR = { { X.x, X.y, X.z, Y.x, Y.y, Y.z, Z.x, Z.y, Z.z } };
    h.WR = WR; h.WT = v3(-0.5 * lx, 0, 0);
    return true;
}
bool MakeGlove(const Package& tex, const SkelMesh& m, const HandPoses& hp, Art& a)
{
    std::vector<Xf> B = BindPose(m);
    int wrist = m.Bone("wrist_L");
    if (wrist < 0) return false;
    // the glove's frame (x towards the fingers, y the pinky, z the back of the hand)
    const M3& WR = hp.WR; const V3 WT = hp.WT;
    auto glove = [&](int p) { return WR * InFrame(B[wrist], m.points[p]) + WT; };
    int boneIdx[512]; for (int i = 0; i < 512; ++i) boneIdx[i] = -1;
    for (int i = 0; i < kHandBones; ++i) { int b = m.Bone(kGloveBones[i]); if (b < 0 || b >= 512) return false; boneIdx[b] = i; }
    // the glove: every triangle wholly on the wrist and the fingers
    std::vector<int> tris, knife;
    for (size_t t = 0; t < m.tris.size(); ++t) {
        bool g = true, kn = true;
        for (int j = 0; j < 3; ++j) {
            int p = m.wedges[m.tris[t].w[j]].point;
            g = g && AllBones(m, p, [&](const std::string& n) { for (const char* b : kGloveBones) if (n == b) return true; return false; });
            kn = kn && AllBones(m, p, [](const std::string& n) { return n == "knife"; });
        }
        if (g) tris.push_back((int)t);
        else if (kn) knife.push_back((int)t);
    }
    Built gl; BuildIndexed(m, tris, glove, gl);
    if ((int)gl.wedge.size() != kHandVerts || (int)gl.index.size() != kHandIdx) {
        ALOG("Game art: the glove came out with %d vertices, %d corners (not %d, %d)", (int)gl.wedge.size(), (int)gl.index.size(), kHandVerts, kHandIdx);
        return false;
    }
    for (int v = 0; v < kHandVerts; ++v) {
        HVert& h = a.handVert[v];
        const SkWedge& w = m.wedges[gl.wedge[v]];
        Put3(h.p, gl.pos[v]); Put3(h.n, gl.nrm[v]); h.u = w.u; h.v = w.v;
        // its bones: the heaviest first, at most three, weights in 255ths summing to one (the heaviest takes the rest)
        std::vector<std::pair<float, int>> inf = m.pointInfl[w.point];
        std::stable_sort(inf.begin(), inf.end(), [](const std::pair<float, int>& x, const std::pair<float, int>& y) { return x.first > y.first; });
        int rest = 255;
        for (int j = 2; j >= 0; --j) {
            h.b[j] = 0; h.w[j] = 0.0f;
            if (j >= (int)inf.size()) continue;
            int q = j ? (int)nearbyint(inf[j].first * 255.0) : rest;
            rest -= q;
            h.b[j] = (unsigned char)boneIdx[inf[j].second]; h.w[j] = (float)(q / 255.0);
        }
    }
    for (int i = 0; i < kHandIdx; ++i) a.handIndex[i] = (unsigned short)gl.index[i];
    // the bones: the glove's own frame at the wrist; the fingers as the full body's hands have them (open: bound)
    for (int i = 0; i < kHandBones; ++i) {
        HBone& h = a.handBone[i];
        h.parent = kGloveParent[i];
        Put3(h.lp, hp.lp[i]);
        for (int k = 0; k < 4; ++k) { h.qOpen[k] = (float)hp.open[i][k]; h.qClose[k] = (float)hp.close[i][k]; }
        if (i == 0) {
            for (int k = 0; k < 9; ++k) h.bR[k] = (float)WR.m[k];
            Put3(h.bP, WT);
            h.group = -1;
            continue;
        }
        h.group = i <= 3 ? 0 : i <= 6 ? 1 : 2;                // (each finger curls with its touch: thumb, index, the rest)
        const HBone& p = a.handBone[h.parent];
        M3 PR; for (int k = 0; k < 9; ++k) PR.m[k] = p.bR[k];
        double q[4] = { h.qOpen[0], h.qOpen[1], h.qOpen[2], h.qOpen[3] };
        M3 R = PR * QMat(q);
        for (int k = 0; k < 9; ++k) h.bR[k] = (float)R.m[k];
        V3 P = v3(p.bP[0], p.bP[1], p.bP[2]) + PR * v3(h.lp[0], h.lp[1], h.lp[2]);
        Put3(h.bP, P);
    }
    // the knife: its blade's own triangles, a little forward of the glove (as RCVR placed it)
    const V3 kKnifeAt = v3(1.19773, 0.07168, -0.01556);
    Built kn; BuildIndexed(m, knife, [&](int p) { return glove(p) + kKnifeAt; }, kn);
    if ((int)kn.wedge.size() != kKnifeVerts || (int)kn.index.size() != kKnifeIdx) {
        ALOG("Game art: the knife came out with %d vertices, %d corners", (int)kn.wedge.size(), (int)kn.index.size()); return false;
    }
    for (int v = 0; v < kKnifeVerts; ++v) {
        GVert& g = a.knifeVert[v]; const SkWedge& w = m.wedges[kn.wedge[v]];
        Put3(g.p, kn.pos[v]); Put3(g.n, kn.nrm[v]); g.u = w.u; g.v = w.v;
    }
    for (int i = 0; i < kKnifeIdx; ++i) a.knifeIndex[i] = (unsigned short)kn.index[i];
    // the texture (its alpha as the game's)
    Image img;
    if (!ReadTexture(tex, "HudArms", "HudArms", img, kHandTexW, kHandTexH)) return false;
    for (int i = 0; i < kHandTexW * kHandTexH; ++i) { const uint8_t* c = &img.px[(size_t)i * 4]; a.handTex[i] = ARGB(c[0], c[1], c[2], c[3]); }
    return true;
}

// ---- the commando's hand on each gun: that gun's first-person arms, posed as its idle starts, in its weaponAttach
// frame (exported axes), moved to RCVR's grip frame for it. (A few triangles of some are left out: as RCVR has them.)
const int kExclUzi[] = { 1880, 1934, 2120, 2122, 2124, 2171, 2175, 2235, 2304, 2324, 2337, 2361, 2446, 2477, 2549, 2551, 2554, 2611 };
const int kExclBow[] = { 2688, 2694, 2768, 2799, 2806, 2812 };
const int kExclShotgun[][2] = { {0, 171}, {173, 175}, {177, 177}, {186, 190}, {205, 205}, {213, 213}, {216, 217}, {219, 221}, {232, 232},
    {254, 254}, {257, 257}, {270, 270}, {302, 303}, {312, 314}, {349, 351}, {355, 355}, {357, 358}, {407, 407}, {410, 410}, {416, 416},
    {566, 566}, {573, 573}, {815, 815}, {828, 829}, {1685, 1718} };
struct GripRecipe { const char* mesh; const char* anims; char hand; double off[3]; float bottom[3]; int nv, ni; int baseTris; };
const GripRecipe kGrips[kNumGripMeshes] = {
    { "HudArmsDC17m",     "HudArmsDC17mSet",     'R', {  2.96418, -1.44009,  1.01205 }, { -6.5837f, -0.17663f, -11.075f }, 358, 1608, 3508 },
    { "HudArmsDC15s",     "HudArmsDC15sSet",     'R', {  0.0,      0.0,      0.0     }, { -9.182f, 0.36187f, -10.619f },   270, 1278, 2851 },
    { "HudArmsUzi",       "HudArmsUziSet",       'R', {  2.96421, -1.44013,  1.01206 }, { -6.5837f, -0.17663f, -11.075f }, 381, 1725, 3059 },
    { "HudArmsShotgun",   "HudArmsShotgunSet",   'R', {  2.96421, -1.44012,  1.01206 }, { -6.5837f, -0.17663f, -11.075f }, 384, 1749, 3345 },
    { "HudArmsTranRifle", "HudArmsTranRifleSet", 'R', { -5.09054, -1.12499, -8.04927 }, { -11.674f, -1.3016f, -19.124f },  270, 1278, 3897 },
    { "HudArmsConc",      "HudArmsConcSet",      'R', {  2.96405, -1.44001,  1.01203 }, { -6.5837f, -0.17663f, -11.075f }, 270, 1278, 4250 },
    { "HudArmsBow",       "HudArmsBowSet",       'R', {  2.96409, -1.43999,  1.01206 }, { -6.5837f, -0.17663f, -11.075f }, 269, 1260, 3607 },
    { "HudArmsEliteBeam", "HudArmsEliteBeamSet", 'R', { -8.75534, -0.43510, -1.35401 }, { -15.339f, -0.61169f, -12.429f }, 270, 1278, 3855 },
    { "HudArmsShotgun",   "HudArmsShotgunSet",   'L', {  0.0,      0.0,      0.0     }, { 31.962f, 12.935f, 4.7324f },     310, 1464, 3345 },   // the left hand on its side handle
    { "HudArmsTranRifle", "HudArmsTranRifleSet", 'L', { -5.09055, -1.12498, -8.04931 }, { 20.131f, 15.769f, -23.147f },    310, 1464, 3897 },   // ...and on the heavy repeater's side grip
};
bool Excluded(int g, int t)
{
    if (g == 2) { for (int x : kExclUzi) if (x == t) return true; }
    else if (g == 6) { for (int x : kExclBow) if (x == t) return true; }
    else if (g == 3) { for (const auto& r : kExclShotgun) if (t >= r[0] && t <= r[1]) return true; }
    return false;
}
// The full body's own hand on each gun (ue2.cpp) - RCVR's fit of the body's hand to each grip mesh: which hand, where its
// wrist sits in the grip mesh's frame, and for the three guns whose first-person hand is one rigid piece (no finger bones
// of its own) the wrist's turn too and how far each finger curls from open to the fist (thumb, index, middle, ring, pinky;
// three bones each). The others' wrists turn and fingers bend as the game's arms hold the gun.
struct BodyFit { int side; double wT[3]; const double* wR; const double* curl; };
const double kFitR0[9] = { 0.0164175, -0.999859, 0.00345298, 0.999786, 0.0163727, -0.0126145, 0.0125562, 0.00365935, 0.999914 };
const double kFitR2[9] = { 0.00143192, -0.999935, 0.0112816, 0.999948, 0.00131825, -0.0100763, 0.0100608, 0.0112955, 0.999885 };
const double kFitR3[9] = { -0.026682, -0.999513, 0.016196, 0.999644, -0.0266848, 4.52114e-05, 0.000386999, 0.0161915, 0.999869 };
const double kFitC0[15] = { 0, 0.02720, 0, 0.05820, 0.66231, 0.36128, 0.89380, 0.49943, 0.27820, 1, 0.61946, 0.58597, 0.91857, 0.64742, 0.18487 };
const double kFitC2[15] = { 0, 0.02442, 0, 0.15879, 0.26457, 0.68827, 0.87166, 0.51890, 0.27605, 1, 0.61735, 0.60723, 0.88518, 0.65713, 0.21173 };
const double kFitC3[15] = { 0, 0, 0, 0.35720, 1, 0.01754, 0.84946, 0.53264, 0.36546, 1, 0.60623, 0.51183, 0.88619, 0.59336, 0.19882 };
const BodyFit kBodyFit[kNumGripMeshes] = {
    { 1, { -14.5575, -5.26032, -4.40377 }, kFitR0, kFitC0 },
    { 1, { -17.5034, -4.05078, -5.46547 }, nullptr, nullptr },
    { 1, { -14.5783, -5.39495, -4.32589 }, kFitR2, kFitC2 },
    { 1, { -14.5094, -5.80081, -4.55952 }, kFitR3, kFitC3 },
    { 1, { -14.7879, -5.82068, -4.27767 }, nullptr, nullptr },
    { 1, { -14.5896, -5.50355, -4.45307 }, nullptr, nullptr },
    { 1, { -14.5165, -5.51213, -4.45536 }, nullptr, nullptr },
    { 1, { -15.6831, -0.706915, 2.37769 }, nullptr, nullptr },
    { 0, { 24.7993, 18.3152, 9.68379 }, nullptr, nullptr },
    { 0, { 10.349, 22.1098, -26.669 }, nullptr, nullptr },
};
bool MakeGrips(const Package& anim, const HandPoses& hp, Art& a)
{
    // (v165: each gun on its own - one a mod has changed leaves that gun the plain glove round it, not all of them)
    int nv = 0, ni = 0, made = 0;
    auto grip = [&](int g) -> bool {
        const GripRecipe& rc = kGrips[g];
        SkelMesh m;
        if (!ReadSkelMesh(anim, rc.mesh, m)) return false;
        if ((int)m.tris.size() != rc.baseTris) { ALOG("Game art: %s has %d triangles (not %d)", rc.mesh, (int)m.tris.size(), rc.baseTris); return false; }
        std::map<std::string, AnimKey> keys;
        if (!ReadAnimKey(anim, rc.anims, "Idle", 0, keys)) return false;
        std::vector<Xf> B = BindPose(m), P = Posed(m, keys);
        int at = m.Bone("weaponAttach_R");
        if (at < 0) return false;
        // the body's own hand on it: the wrist's turn in the grip mesh's frame and the fingers, as this model has them
        // posed (or RCVR's fit, for a rigid hand)
        const BodyFit& fit = kBodyFit[g];
        BodyGrip& bg = a.bodyGrip[g];
        bg.side = fit.side;
        for (int k = 0; k < 3; ++k) { bg.wT[k] = (float)fit.wT[k]; bg.bottom[k] = rc.bottom[k]; }
        if (fit.wR) for (int k = 0; k < 9; ++k) bg.wR[k] = (float)fit.wR[k];
        else {
            int wb = m.Bone(rc.hand == 'R' ? "wrist_R" : "wrist_L");
            if (wb < 0) return false;
            M3 Rat = { { P[at].R.m[0], P[at].R.m[3], P[at].R.m[6], P[at].R.m[1], P[at].R.m[4], P[at].R.m[7], P[at].R.m[2], P[at].R.m[5], P[at].R.m[8] } };
            M3 R = Rat * P[wb].R;
            for (int k = 0; k < 9; ++k) bg.wR[k] = (float)(((k / 3 == 1) != (k % 3 == 1)) ? -R.m[k] : R.m[k]);   // (mirrored: y)
        }
        for (int f = 0; f < 15; ++f) {
            double q[4];
            if (fit.curl) QSlerp(hp.open[f + 1], hp.close[f + 1], fit.curl[f], q);
            else {
                std::string n = kGloveBones[f + 1];
                n[n.size() - 2] = rc.hand;                    // (thumb_L1 -> thumb_R1 for a right hand)
                int b = m.Bone(n.c_str());
                if (b < 0) { ALOG("Game art: %s has no %s", rc.mesh, n.c_str()); return false; }
                auto it = keys.find(n);
                MirQ(it != keys.end() && it->second.hasRot ? it->second.q : m.bones[b].q, q);
            }
            for (int k = 0; k < 4; ++k) bg.q[f][k] = (float)q[k];
        }
        std::string w = rc.hand == 'R' ? "wrist_R" : "wrist_L", s1 = rc.hand == 'R' ? "_R1" : "_L1", s2 = rc.hand == 'R' ? "_R2" : "_L2", s3 = rc.hand == 'R' ? "_R3" : "_L3";
        auto handBone = [&](const std::string& n) {
            if (n == w) return true;
            size_t L = n.size();
            return L > 3 && (n.compare(L - 3, 3, s1) == 0 || n.compare(L - 3, 3, s2) == 0 || n.compare(L - 3, 3, s3) == 0);
        };
        std::vector<int> tris;
        for (size_t t = 0; t < m.tris.size(); ++t) {
            bool in = true;
            for (int j = 0; j < 3 && in; ++j) in = AllBones(m, m.wedges[m.tris[t].w[j]].point, handBone);
            if (in && !Excluded(g, (int)t)) tris.push_back((int)t);
        }
        V3 off = v3(rc.off[0], rc.off[1], rc.off[2]);
        Built b; BuildIndexed(m, tris, [&](int p) { return InFrame(P[at], Skin(m, B, P, p)) + off; }, b);
        if ((int)b.wedge.size() != rc.nv || (int)b.index.size() != rc.ni || nv + rc.nv > (int)(sizeof(a.gripVert) / sizeof(a.gripVert[0])) ||
            ni + rc.ni > (int)(sizeof(a.gripIndex) / sizeof(a.gripIndex[0]))) {
            ALOG("Game art: the hand on %s came out with %d vertices, %d corners (not %d, %d)", rc.mesh, (int)b.wedge.size(), (int)b.index.size(), rc.nv, rc.ni);
            return false;
        }
        GripMesh& gm = a.grip[g];
        gm.v = &a.gripVert[nv]; gm.nv = rc.nv; gm.idx = &a.gripIndex[ni]; gm.ni = rc.ni;
        memcpy(gm.bottom, rc.bottom, sizeof(gm.bottom));
        for (int v = 0; v < rc.nv; ++v) {
            GVert& o = a.gripVert[nv + v]; const SkWedge& sw = m.wedges[b.wedge[v]];
            Put3(o.p, b.pos[v]); Put3(o.n, b.nrm[v]); o.u = sw.u; o.v = sw.v;
        }
        for (int i = 0; i < rc.ni; ++i) a.gripIndex[ni + i] = (unsigned short)b.index[i];
        nv += rc.nv; ni += rc.ni;
        return true;
    };
    for (int g = 0; g < kNumGripMeshes; ++g) {
        a.grip[g].v = nullptr; a.grip[g].nv = 0; a.grip[g].idx = nullptr; a.grip[g].ni = 0;
        if (grip(g)) ++made;
    }
    return made > 0;
}

// ---- the clone guns' ammo counter panels (each gun's first-person model's own, by material), a little off the gun
// as the third-person model in your hand needs them; and their digits' texture, premultiplied
struct DispRecipe { const char* mesh; const char* mat[4]; double off[4][3]; int n; };
const DispRecipe kDisps[4] = {
    { "HudArmsDC17m", { "DC17mDigit100", "DC17mDigit10", "DC17mDigit1", "DC17mChargeCount_Pan" },
      { { 0, 0.56831, 0.29200 }, { 0, 0.56831, 0.29200 }, { 0, 0.56831, 0.29200 }, { -0.45801, 0.00041, 0.27174 } }, 222 },
    { "HudArmsSniper", { "DC17mDigit100", "DC17mDigit10", "DC17mDigit1", "DC17mChargeCount_Pan" },
      { { 0, 1.12040, 0.57567 }, { 0, 1.12040, 0.57567 }, { 0, 1.12040, 0.57567 }, { -0.06003, -0.00007, -0.00004 } }, 204 },
    { "HudArmsAntiArmor", { nullptr, nullptr, "DC17mClipCount_Pan", nullptr },
      { { 0, 0, 0 }, { 0, 0, 0 }, { -0.14985, -0.00003, 0.00011 }, { 0, 0, 0 } }, 18 },
    { "HudArmsDC15s", { nullptr, nullptr, nullptr, "DC17mChargeCount_Pan" },
      { { 0, 0, 0 }, { 0, 0, 0 }, { 0, 0, 0 }, { -0.05633, -0.00006, 0.02023 } }, 12 },
};
bool MakeDisplays(const Package& anim, const Package& tex, Art& a)
{
    int nv = 0, made = 0;
    auto disp = [&](int d) -> bool {
        const DispRecipe& rc = kDisps[d];
        SkelMesh m;
        if (!ReadSkelMesh(anim, rc.mesh, m)) return false;
        std::vector<Xf> B = BindPose(m);
        int at = m.Bone("weaponAttach_R");
        if (at < 0) return false;
        int start = nv;
        for (const SkTri& t : m.tris) {
            std::string tn = m.TriTex(t);
            int ch = -1;
            for (int c = 0; c < 4; ++c) if (rc.mat[c] && tn == rc.mat[c]) ch = c;
            if (ch < 0) continue;
            if (nv + 3 > (int)(sizeof(a.dispVert) / sizeof(a.dispVert[0]))) {
                if (!s_moddedCompat) return false;
                nv = start - 1;                               // force LOD0 fallback below
                break;
            }
            for (int j : { 1, 0, 2 }) {
                const SkWedge& w = m.wedges[t.w[j]];
                DVert& o = a.dispVert[nv++];
                Put3(o.p, InFrame(B[at], m.points[w.point]) + v3(rc.off[ch][0], rc.off[ch][1], rc.off[ch][2]));
                o.u = w.u; o.v = w.v; o.ch = ch;
            }
        }
        if (nv - start != rc.n && s_moddedCompat && !m.lod0Tris.empty()) {
            nv = start;
            bool aaLod0 = false;
            for (const SkTri& t : m.lod0Tris) {
                std::string tn = m.Lod0TriTex(t);
                int ch = -1;
                for (int c = 0; c < 4; ++c) if (rc.mat[c] && tn == rc.mat[c]) ch = c;
                if (ch < 0 && d == 2 && tn == "DC17mDigit1") {
                    bool uvOk = true;
                    for (int j = 0; j < 3 && uvOk; ++j) {
                        const SkWedge& w = m.lod0Wedges[t.w[j]];
                        if (!(w.u >= 0.89f && w.u <= 1.01f && w.v >= 0.35f && w.v <= 0.52f)) uvOk = false;
                    }
                    if (uvOk) { ch = 2; aaLod0 = true; }
                }
                if (ch < 0) continue;
                if (nv + 3 > (int)(sizeof(a.dispVert) / sizeof(a.dispVert[0]))) return false;
                V3 off = (d == 2 && aaLod0) ? v3(-0.42, 0.0, 0.0) : v3(rc.off[ch][0], rc.off[ch][1], rc.off[ch][2]);
                for (int j : { 1, 0, 2 }) {
                    const SkWedge& w = m.lod0Wedges[t.w[j]];
                    DVert& o = a.dispVert[nv++];
                    Put3(o.p, InFrame(B[at], m.lod0Points[w.point]) + off);
                    o.u = w.u; o.v = w.v; o.ch = ch;
                }
            }
            if (nv - start == rc.n) ALOG("Game art: %s's counter matched via LOD0 fallback (%d corners)", rc.mesh, rc.n);
        }
        if (nv - start != rc.n) { ALOG("Game art: %s's counter came out with %d corners (not %d)", rc.mesh, nv - start, rc.n); nv = start; return false; }
        a.gunDisp[d].v = &a.dispVert[start]; a.gunDisp[d].n = rc.n;
        return true;
    };
    for (int d = 0; d < 4; ++d) {                             // (v165: each gun on its own)
        a.gunDisp[d].v = nullptr; a.gunDisp[d].n = 0;
        const int was = nv;
        if (disp(d)) ++made; else nv = was;
    }
    if (!made) return false;
    Image img;
    if (!ReadTexture(tex, "HudArmsDC17m", "DC17mAmmo", img, kAmmoTexW, kAmmoTexH)) return false;
    // The digits are drawn through their alpha. A pack's picture can have none: the Remaster's is opaque throughout (its mask is
    // a texture of its own), and one all clear would draw nothing at all (v170).
    int minA = 255, maxA = 0;
    for (size_t i = 3; i < img.px.size(); i += 4) { minA = std::min(minA, (int)img.px[i]); maxA = std::max(maxA, (int)img.px[i]); }
    if (s_moddedCompat && (minA >= 250 || maxA < 24)) {
        Image mask;
        int lo = 255, hi = 0;
        if (tex.Find("DC17mAmmoEmissionMask", "Texture") && ReadTexture(tex, "HudArmsDC17m", "DC17mAmmoEmissionMask", mask, kAmmoTexW, kAmmoTexH))
            for (size_t i = 3; i < mask.px.size(); i += 4) { lo = std::min(lo, (int)mask.px[i]); hi = std::max(hi, (int)mask.px[i]); }
        const bool use = lo < 200 && hi >= 24;
        for (size_t i = 0; i + 3 < img.px.size(); i += 4)
            img.px[i + 3] = use ? mask.px[i + 3] : std::max(img.px[i], std::max(img.px[i + 1], img.px[i + 2]));
        ALOG("Game art: the ammo counter's texture has no alpha of its own here - %s", use ? "taken from DC17mAmmoEmissionMask" : "its brightness is used");
    }
    for (int i = 0; i < kAmmoTexW * kAmmoTexH; ++i) {
        const uint8_t* c = &img.px[(size_t)i * 4]; int al = c[3];
        a.ammoTex[i] = ARGB((c[0] * al + 127) / 255, (c[1] * al + 127) / 255, (c[2] * al + 127) / 255, al);
    }
    return true;
}

// ---- the DC-17m's power cells: the first-person blaster's and sniper's own (their Clip bone's cell triangles),
// about the Clip bone, flat-shaded (each face turned out from the cell's middle); and the gun's texture, shrunk to 256
bool MakeCells(const Package& anim, const Package& tex, Art& a)
{
    const char* meshes[2] = { "HudArmsDC17m", "HudArmsSniper" };
    const int counts[2] = { 336, 600 };
    int nv = 0, made = 0;
    auto cell = [&](int c) -> bool {
        SkelMesh m;
        if (!ReadSkelMesh(anim, meshes[c], m)) return false;
        std::vector<Xf> B = BindPose(m);
        int at = m.Bone("weaponAttach_R"), clip = m.Bone("Clip");
        if (at < 0 || clip < 0) return false;
        V3 bone = InFrame(B[at], B[clip].t);
        std::vector<V3> P; std::vector<float> UV;
        for (const SkTri& t : m.tris) {
            if (m.TriTex(t) != "DC17m_Blaster_Shader") continue;
            bool on = true;
            for (int j = 0; j < 3 && on; ++j) on = AllBones(m, m.wedges[t.w[j]].point, [](const std::string& n) { return n == "Clip"; });
            if (!on) continue;
            for (int j : { 1, 0, 2 }) {
                const SkWedge& w = m.wedges[t.w[j]];
                P.push_back(InFrame(B[at], m.points[w.point]) - bone); UV.push_back(w.u); UV.push_back(w.v);
            }
        }
        if (P.empty() && s_moddedCompat) {
            for (const SkTri& t : m.tris) {
                bool on = true;
                for (int j = 0; j < 3 && on; ++j) on = AllBones(m, m.wedges[t.w[j]].point, [](const std::string& n) { return n == "Clip"; });
                if (!on) continue;
                float au = 0.0f, av = 0.0f;
                for (int j = 0; j < 3; ++j) { au += m.wedges[t.w[j]].u; av += m.wedges[t.w[j]].v; }
                au /= 3.0f; av /= 3.0f;
                if (c == 0 && av < 0.35f) continue;           // HudArmsDC17m: exclude charge-bar tris
                if (c == 1 && au > 0.45f) continue;           // HudArmsSniper: exclude charge-bar tris
                for (int j : { 1, 0, 2 }) {
                    const SkWedge& w = m.wedges[t.w[j]];
                    P.push_back(InFrame(B[at], m.points[w.point]) - bone); UV.push_back(w.u); UV.push_back(w.v);
                }
            }
            if (!P.empty()) ALOG("Game art: %s's cell matched via Clip-bone fallback (%d corners)", meshes[c], (int)P.size());
        }
        const int cnt = (int)P.size();                        // (v165: a mod's own model of it, if it's one that can be drawn)
        if (cnt != counts[c]) ALOG("Game art: %s's cell came out with %d corners (the game's own has %d: a mod's model?)%s", meshes[c], cnt, counts[c],
                                   cnt >= 36 && cnt <= 6000 ? " - used as it is" : "");
        if ((cnt != counts[c] && (cnt < 36 || cnt > 6000)) || nv + cnt > (int)(sizeof(a.magVert) / sizeof(a.magVert[0]))) return false;
        std::vector<V3> N; FlatNormals(P, N, true);
        MagMesh& mm = a.magMesh[c];
        mm.v = &a.magVert[nv]; mm.n = cnt; Put3(mm.bone, bone);
        V3 lo = P[0], hi = P[0];
        for (size_t i = 0; i < P.size(); ++i) {
            MagVert& o = a.magVert[nv + i];
            Put3(o.p, P[i]); Put3(o.n, N[i]); o.u = UV[i * 2]; o.v = UV[i * 2 + 1];
            lo = v3(std::min(lo.x, P[i].x), std::min(lo.y, P[i].y), std::min(lo.z, P[i].z));
            hi = v3(std::max(hi.x, P[i].x), std::max(hi.y, P[i].y), std::max(hi.z, P[i].z));
        }
        Put3(mm.lo, lo); Put3(mm.hi, hi);
        nv += cnt;
        return true;
    };
    for (int c = 0; c < 2; ++c) { a.magMesh[c] = MagMesh(); if (cell(c)) ++made; }
    if (!made) return false;
    Image img;
    if (!ReadTexture(tex, "HudArmsDC17m", "DC17m_Base", img)) {   // (v170: a plain grey cell is better than an empty hand)
        ALOG("Game art: the power cells are drawn plain grey");
        for (int i = 0; i < kMagTexW * kMagTexH; ++i) a.magTex[i] = ARGB(112, 116, 122, 255);
        return true;
    }
    Image s = PilLanczos(img, 0, 0, img.w, img.h, kMagTexW, kMagTexH);
    for (int i = 0; i < kMagTexW * kMagTexH; ++i) { const uint8_t* c = &s.px[(size_t)i * 4]; a.magTex[i] = ARGB(c[0], c[1], c[2], 255); }
    return true;
}

// ---- the anti-armour round: the game's own model (weapons.usx), exported axes, smooth-shaded (faces more than 50
// degrees apart kept sharp; the tail's inner ring shaded as if it faced out), and its texture
bool MakeRound(const Package& sm, const Package& pick, Art& a)
{
    a.roundVertCount = 0;
    StaticMesh s;
    if (!ReadStaticMesh(sm, "DC17mAntiArmorAmmo", s)) return false;
    if (!s_moddedCompat) {
        if ((int)s.idx.size() != kRoundVerts) { ALOG("Game art: the round has %d corners (not %d)", (int)s.idx.size(), kRoundVerts); return false; }
    } else if (s.idx.size() < 3 || s.idx.size() > (size_t)kMaxRoundVerts || (s.idx.size() % 3) != 0) {
        ALOG("Game art: the round has %d corners (max %d)", (int)s.idx.size(), kMaxRoundVerts); return false;
    }
    std::vector<V3> P; std::vector<uint64_t> K; std::vector<int> src;
    for (size_t f = 0; f * 3 < s.idx.size(); ++f)
        for (int j : { 1, 0, 2 }) { int i = s.idx[f * 3 + j]; P.push_back(Mirror(s.pos[i])); K.push_back(PlaceKey(Mirror(s.pos[i]), 10000.0)); src.push_back(i); }
    std::vector<V3> N; CornerNormals(P, K, cos(50.0 * 3.14159265358979323846 / 180.0), true, N);
    for (size_t i = 0; i < P.size(); ++i) {
        V3 rad = v3(0, P[i].y, P[i].z); double l = len(rad);
        if (l > 1e-9 && dot(N[i], rad * (1.0 / l)) < -0.5) N[i] = N[i] * -1.0;
        RoundVert& o = a.roundVert[i];
        Put3(o.p, P[i]); Put3(o.n, N[i]); o.u = s.uv[src[i] * 2]; o.v = s.uv[src[i] * 2 + 1];
    }
    a.roundVertCount = (int)P.size();
    if (a.roundVertCount != kRoundVerts) ALOG("Game art: anti-armour round loaded with %d corners (stock %d)", a.roundVertCount, kRoundVerts);
    Image img;
    if (!ReadTexture(pick, "ClonePickups", "AntiArmorBox", img, kRoundTexW, kRoundTexH)) return false;
    for (int i = 0; i < kRoundTexW * kRoundTexH; ++i) { const uint8_t* c = &img.px[(size_t)i * 4]; a.roundTex[i] = ARGB(c[0], c[1], c[2], 255); }
    return true;
}

// ---- the Trandoshan guns' magazines, about their magazine bone in the third-person model (the gun in your hand),
// each with a texture of its own cut from its gun's textures
// a texture atlas: filled dark, then pieces of the gun's textures put in it
void Fill(unsigned int* px, int n) { for (int i = 0; i < n; ++i) px[i] = ARGB(40, 30, 25, 255); }
void Paste(unsigned int* px, int W, const Image& s, int x0, int y0)
{
    for (int y = 0; y < s.h; ++y) for (int x = 0; x < s.w; ++x) { const uint8_t* c = s.at(x, y); px[(y0 + y) * W + x0 + x] = ARGB(c[0], c[1], c[2], 255); }
}
// A triangle list for a magazine from a skeletal mesh: the triangles on `bones`, about bone `about`, then M p + t;
// each material's texture coordinates moved into the atlas (u' = su u + ou, v' = sv v + ov)
struct UvMap { const char* mat; double su, ou, sv, ov; };
bool TrFromSkel(const Package& anim, const char* mesh, const char* const* bones, const char* about, const double M[9], const double t[3],
                const UvMap* maps, int nMaps, double crease, bool area, std::vector<V3>& P, std::vector<V3>& N, std::vector<float>& UV)
{
    SkelMesh m;
    if (!ReadSkelMesh(anim, mesh, m)) return false;
    std::vector<Xf> B = BindPose(m);
    int at = m.Bone("weaponAttach_R"), ab = m.Bone(about);
    if (at < 0 || ab < 0) return false;
    V3 o = InFrame(B[at], B[ab].t);
    M3 Mm; for (int i = 0; i < 9; ++i) Mm.m[i] = M[i];
    auto isBone = [&](const std::string& n) { for (const char* const* b = bones; *b; ++b) if (n == *b) return true; return false; };
    std::vector<uint64_t> K;
    for (const SkTri& tr : m.tris) {
        bool on = true, any = false;
        for (int j = 0; j < 3 && on; ++j) {
            int p = m.wedges[tr.w[j]].point;
            on = AllBones(m, p, isBone); any = any || !m.pointInfl[p].empty();
        }
        if (!on || !any) continue;
        std::string tn = m.TriTex(tr);
        const UvMap* mp = nullptr;
        for (int i = 0; i < nMaps; ++i) if (tn == maps[i].mat) mp = &maps[i];
        if (!mp) { ALOG("Game art: %s's magazine has another texture here (%s: a mod's model?)", mesh, tn.c_str()); return false; }
        for (int j : { 1, 0, 2 }) {
            const SkWedge& w = m.wedges[tr.w[j]];
            V3 p = Mm * (InFrame(B[at], m.points[w.point]) - o) + v3(t[0], t[1], t[2]);
            P.push_back(p); K.push_back(PlaceKey(p));
            UV.push_back((float)(mp->su * w.u + mp->ou)); UV.push_back((float)(mp->sv * w.v + mp->ov));
        }
    }
    CornerNormals(P, K, crease, area, N);
    return true;
}
bool MakeTrMags(const Package& anim, const Package& tex, const Package& sm, Art& a)
{
    int nv = 0;
    auto store = [&](int slot, const std::vector<V3>& P, const std::vector<V3>& N, const std::vector<float>& UV, int want, const unsigned int* px, int tw, int th) {
        if ((int)P.size() != want) {                          // (v170: a mod's own model of it, if it's one that can be drawn)
            const bool use = P.size() >= 12 && P.size() <= 2304;
            ALOG("Game art: Trandoshan magazine %d came out with %d corners (the game's own has %d: a mod's model?)%s", slot, (int)P.size(), want, use ? " - used as it is" : "");
            if (!use) return false;
            want = (int)P.size();
        }
        if (nv + want > (int)(sizeof(a.trVert) / sizeof(a.trVert[0]))) return false;
        TrMagMesh& t = a.trMag[slot];
        t.v = &a.trVert[nv]; t.n = want; t.tex = px; t.tw = tw; t.th = th;
        for (int i = 0; i < want; ++i) { MagVert& o = a.trVert[nv + i]; Put3(o.p, P[i]); Put3(o.n, N[i]); o.u = UV[i * 2]; o.v = UV[i * 2 + 1]; }
        nv += want;
        return true;
    };
    a.trMag[1].v = nullptr; a.trMag[1].n = 0; a.trMag[1].tex = nullptr; a.trMag[1].tw = a.trMag[1].th = 0;   // (the SMG's clip: the game's own model)
    for (int i = 0; i < kNumTrMagMesh; ++i) a.trMag[i] = TrMagMesh();
    int made = 0;                                             // (v165: each on its own)
    // the heavy repeater: its box and its belt of rounds (the bones Clip, bullets, bullets2), smooth-shaded; atlas
    // 256 x 128: the box's corner of the gun's texture, and the belt's texture spread out round its seam
    auto rifle = [&]() -> bool {
        static const char* const bones[] = { "Clip", "bullets", "bullets2", nullptr };
        static const double M[9] = { 1.002649841242085, 0.002154388297379806, 0.002287360223497231, -0.0021623748031066588, 1.0026463097945104,
                                     0.003504160265654204, -0.002279811601605278, -0.0035090760921668465, 1.0026460324524034 };
        static const double t[3] = { 5.118680053817215e-06, 3.309257249561881e-06, 5.5321054901469324e-06 };
        static const UvMap maps[2] = { { "HudTrandoRifle_shader", 512.0 / 256, -64.0 / 256, 512.0 / 128, -280.0 / 128 },
                                       { "TranRifleBullets", 0.5 / 1.2, 0.5 + 0.5 * 0.15 / 1.2, 2.0, 0.0 } };
        std::vector<V3> P, N; std::vector<float> UV;
        if (!TrFromSkel(anim, "HudArmsTranRifle", bones, "Clip", M, t, maps, 2, cos(50.0 * 3.14159265358979323846 / 180.0), true, P, N, UV)) return false;
        Image gun, belt;
        if (!ReadTexture(tex, "HudArmsTrandoshanRifle", "HudArmsTrandoshanRifle", gun, 512, 512) || !ReadTexture(tex, "HudArmsTrandoshanRifle", "HudArmsTrandoBullets", belt)) return false;
        unsigned int* px = a.trRifleTex;
        for (int y = 0; y < 128; ++y) for (int x = 0; x < 128; ++x) { const uint8_t* c = gun.at(64 + x, 280 + y); px[y * 256 + x] = ARGB(c[0], c[1], c[2], 255); }
        for (int y = 0; y < 128; ++y)
            for (int x = 0; x < 128; ++x) {                   // the belt: u -0.15 to 1.05 (wrapping), v 0 to 0.5, bilinear
                double u = fmod(-0.15 + (x + 0.5) / 128 * 1.2, 1.0); if (u < 0) u += 1.0;
                double v = (y + 0.5) / 256;
                double fxp = u * belt.w - 0.5, fyp = v * belt.h - 0.5;
                int x0 = (int)floor(fxp), y0 = (int)floor(fyp); double fx = fxp - x0, fy = fyp - y0;
                auto px4 = [&](int xx, int yy) { xx = ((xx % belt.w) + belt.w) % belt.w; yy = ((yy % belt.h) + belt.h) % belt.h; return belt.at(xx, yy); };
                const uint8_t *c00 = px4(x0, y0), *c01 = px4(x0 + 1, y0), *c10 = px4(x0, y0 + 1), *c11 = px4(x0 + 1, y0 + 1);
                int o[3];
                for (int c = 0; c < 3; ++c) o[c] = (int)floor((c00[c] * (1 - fx) + c01[c] * fx) * (1 - fy) + (c10[c] * (1 - fx) + c11[c] * fx) * fy);
                px[y * 256 + 128 + x] = ARGB(o[0], o[1], o[2], 255);
            }
        return store(0, P, N, UV, 444, a.trRifleTex, 256, 128);
    };
    if (rifle()) ++made;
    // the shotgun's shell: the game's own (weapons.usx TrandoshanShotgunShell), at the third-person model's size,
    // flat-shaded; atlas 128 x 128: its corner of the shotgun's texture
    auto shell = [&]() -> bool {
        StaticMesh s;
        if (!ReadStaticMesh(sm, "TrandoshanShotgunShell", s)) return false;
        std::vector<V3> P, N; std::vector<float> UV;
        for (size_t f = 0; f * 3 < s.idx.size(); ++f)
            for (int j : { 1, 0, 2 }) {
                int i = s.idx[f * 3 + j];
                P.push_back(Mirror(s.pos[i]) * (20.0 / 17.0));
                UV.push_back((float)((s.uv[i * 2] * 512 - 307) / 118)); UV.push_back((float)((s.uv[i * 2 + 1] * 512 - 0) / 118));
            }
        FlatNormals(P, N);
        Image gun;
        if (!ReadTexture(tex, "HudArmsShotgun", "HudArmsShotgun", gun, 512, 512)) return false;
        Fill(a.trShellTex, 128 * 128);
        Paste(a.trShellTex, 128, PilLanczos(gun, 307, 0, 118, 103, 128, 111), 0, 0);
        return store(2, P, N, UV, 60, a.trShellTex, 128, 128);
    };
    if (shell()) ++made;
    // the concussion rifle's cell: the first-person model's (its 'piston' bone), turned and sized to the third-person
    // model's; atlas 128 x 256: its strip of the gun's texture
    auto conc = [&]() -> bool {
        static const char* const bones[] = { "piston", nullptr };
        static const double M[9] = { 0.9983652903793546, -4.517742839061897e-08, -0.01742548969470488, 4.144198924554686e-08, 0.9985173512389782,
                                     -2.1441018784838615e-07, 0.017425489694714184, 2.136543168781583e-07, 0.9983652903793324 };
        static const double t[3] = { 1.6364651543199216e-05, 0.00025917735799906895, -1.8180168924547546e-05 };
        const double k = 256.0 / 342.0;
        const UvMap maps[1] = { { "HudArmsConc_Shader", 512 * k / 128, -386 * k / 128, 512 * k / 256, -164 * k / 256 } };
        std::vector<V3> P, N; std::vector<float> UV;
        if (!TrFromSkel(anim, "HudArmsConc", bones, "piston", M, t, maps, 1, 0.5, false, P, N, UV)) return false;
        Image gun;
        if (!ReadTexture(tex, "HudArmsConc", "HudArmsConc", gun, 512, 512)) return false;
        Fill(a.trCellTex, 128 * 256);
        Paste(a.trCellTex, 128, PilLanczos(gun, 386, 164, 126, 342, 94, 256), 0, 0);
        return store(3, P, N, UV, 432, a.trCellTex, 128, 256);
    };
    if (conc()) ++made;
    return made > 0;
}

// ---- the gun models' parts (main.cpp ModulePoint): which of each third-person model's vertices make a part that RCVR
// draws apart, moves or leaves out - the DC-17m's sniper and anti-armour modules and its blaster barrel, the Trandoshan
// SMG's clip and latch, the shotgun's pump slide and the shells painted in its window, the concussion rifle's cell and
// grip, the bowcaster's magazine bar, the rocket launcher's drum, its rockets and the one in its bottom tube. A model is
// drawn a material at a time, in pieces (triangles joined at their corners); which pieces make a part is RCVR's call:
// those lying in a box (model space: x forward, y right, z up), or for the DC-17m's modules what the blaster model hasn't
// got. What's kept is the places of the pieces' vertices (main.cpp finds a drawn piece's vertices among them).
enum { PR_MODULE, PR_BARREL, PR_PIECES, PR_VERTS };
struct PartRecipe { const char* mesh; int rule; float box[6]; float minHiX; int n; };
const PartRecipe kParts[PART_N] = {
    { "DC17mSniper",       PR_MODULE, { 0, 0, 0, 0, 0, 0 }, 0.0f, 162 },   // what the blaster hasn't got (but its cell)
    { "DC17mAntiArmor",    PR_MODULE, { 0, 0, 0, 0, 0, 0 }, 0.0f, 130 },
    { "DC17mBlaster",      PR_BARREL, { 0, 0, 0, 0, 0, 0 }, 0.0f, 42 },    // the barrel's material, less the core's places
    { "TrandoshanUzi",     PR_PIECES, { -11.54f, -3.3f, 6.01f, 5.25f, 3.3f, 11.04f }, -1e9f, 41 },        // its clip
    { "TrandoshanUzi",     PR_PIECES, { 0.79f, -3.17f, 11.62f, 20.12f, 3.12f, 12.35f }, -1e9f, 8 },       // its latch
    { "TrandoshanShotgun", PR_PIECES, { 30.78f, -27.6f, 0.87f, 46.29f, -0.02f, 9.78f }, -1e9f, 46 },      // its slide
    { "TrandoshanShotgun", PR_PIECES, { 12.57f, -6.08f, 2.48f, 29.03f, -5.17f, 7.66f }, -1e9f, 8 },       // the shells in its window
    { "TrandoshanConc",    PR_PIECES, { 4.24f, -3.38f, 4.26f, 15.06f, 3.32f, 11.05f }, -1e9f, 13 },       // its cell
    { "TrandoshanConc",    PR_PIECES, { -15.27f, -5.96f, -10.26f, 4.78f, 5.69f, 6.73f }, -1e9f, 32 },    // its grip
    { "WookieeBow",        PR_VERTS,  { 7.47f, -2.41f, 7.69f, 42.94f, 2.41f, 12.14f }, 0.0f, 13 },        // its bar (one piece with the rail
                                                                                                           //  in front of it: by vertex)
    { "WookieeRocket",     PR_PIECES, { -7.33f, -15.79f, 5.29f, 39.79f, 15.79f, 34.63f }, 7.5f, 259 },    // its drum (reaching past the
                                                                                                           //  breech: not the sights)
    { "WookieeRocket",     PR_PIECES, { 8.92f, -13.0f, 6.62f, 38.49f, 13.01f, 31.78f }, -1e9f, 120 },     // its rockets
    { "WookieeRocket",     PR_PIECES, { 8.92f, -4.53f, 6.62f, 38.49f, 4.54f, 15.7f }, -1e9f, 24 },        // the one in the bottom tube
    { "DC17mBlaster",      PR_PIECES, { 16.55f, -5.35f, 9.75f, 17.88f, -3.20f, 12.65f }, -1e9f, 0 },       // the left-side charging handle (RCR)
};
// (main.cpp MagPiece: a piece of the DC-17m's power cell, on either side of the gun)
bool CellPiece(V3 lo, V3 hi)
{
    if (lo.x < 6.0 || hi.x > 14.5 || lo.z < 3.5 || hi.z > 8.5) return false;
    return (lo.y >= -15.5 && hi.y <= -1.5 && lo.y < -5.0) || (lo.y >= 1.5 && hi.y <= 15.5 && hi.y > 5.0);
}
struct Piece { std::vector<int> v; V3 lo, hi; };
// A section's pieces: its triangles joined where they share a vertex.
std::vector<Piece> Pieces(const StaticMesh& s, int sec)
{
    const StaticMesh::Sec& sc = s.sec[sec];
    std::map<int, int> par;
    std::function<int(int)> find = [&](int x) { int r = x; while (par[r] != r) r = par[r]; while (par[x] != r) { int n = par[x]; par[x] = r; x = n; } return r; };
    for (int i = 0; i < sc.nTris * 3; ++i) par.emplace(s.idx[sc.first + i], s.idx[sc.first + i]);
    for (int t = 0; t < sc.nTris; ++t) {
        int a = find(s.idx[sc.first + t * 3]), b = find(s.idx[sc.first + t * 3 + 1]);
        par[b] = a; int c = find(s.idx[sc.first + t * 3 + 2]); par[c] = find(a);
    }
    std::map<int, int> slot; std::vector<Piece> out;
    for (auto& kv : par) {
        int r = find(kv.first);
        auto it = slot.find(r);
        if (it == slot.end()) { it = slot.emplace(r, (int)out.size()).first; Piece p; p.lo = p.hi = s.pos[kv.first]; out.push_back(p); }
        Piece& p = out[it->second];
        p.v.push_back(kv.first);
        V3 q = s.pos[kv.first];
        p.lo = v3(std::min(p.lo.x, q.x), std::min(p.lo.y, q.y), std::min(p.lo.z, q.z)); p.hi = v3(std::max(p.hi.x, q.x), std::max(p.hi.y, q.y), std::max(p.hi.z, q.z));
    }
    return out;
}
bool Near(V3 a, V3 b, double e) { return fabs(a.x - b.x) < e && fabs(a.y - b.y) < e && fabs(a.z - b.z) < e; }
bool NearAny(V3 a, const std::vector<V3>& set, double e) { for (const V3& b : set) if (Near(a, b, e)) return true; return false; }
// Places, looked up by where they are (v170: a mod's model can have ten times the game's own): as NearAny over the lot.
struct Places {
    double e; std::map<std::array<int, 3>, std::vector<V3>> at; size_t n = 0;
    explicit Places(double e_) : e(e_) {}
    int Cell(double x) const { return (int)floor(x / e); }
    void Add(V3 p) { at[{ Cell(p.x), Cell(p.y), Cell(p.z) }].push_back(p); ++n; }
    bool Has(V3 p) const
    {
        const int x = Cell(p.x), y = Cell(p.y), z = Cell(p.z);
        for (int i = x - 1; i <= x + 1; ++i) for (int j = y - 1; j <= y + 1; ++j) for (int k = z - 1; k <= z + 1; ++k) {
            auto it = at.find({ i, j, k });
            if (it != at.end() && NearAny(p, it->second, e)) return true;
        }
        return false;
    }
};
bool MakeParts(const Package& sm, Art& a)
{
    StaticMesh blaster;
    const bool haveBlaster = ReadStaticMesh(sm, "DC17mBlaster", blaster) && !blaster.pos.empty();   // (v170: without it, the other guns' parts still)
    V3 bLo = v3(1e30, 1e30, 1e30), bHi = v3(-1e30, -1e30, -1e30);
    for (const V3& p : blaster.pos) {
        bLo = v3(std::min(bLo.x, p.x), std::min(bLo.y, p.y), std::min(bLo.z, p.z)); bHi = v3(std::max(bHi.x, p.x), std::max(bHi.y, p.y), std::max(bHi.z, p.z));
    }
    std::map<std::string, StaticMesh> models;
    int used = 0, made = 0;
    const int cap = (int)(sizeof(a.partPt) / sizeof(a.partPt[0]));
    // (v165: each part on its own. One a mod's model hasn't got the way the game's has used to take every other one with
    // it: no attachments on your chest because the bowcaster was changed.)
    auto part = [&](int pi) -> bool {
        const PartRecipe& rc = kParts[pi];
        if (!models.count(rc.mesh)) { StaticMesh s; if (!ReadStaticMesh(sm, rc.mesh, s)) return false; models[rc.mesh] = s; }
        const StaticMesh& s = models[rc.mesh];
        std::vector<V3> pts;
        Places seen(1e-4);
        auto add = [&](V3 p) { if (!seen.Has(p)) { seen.Add(p); pts.push_back(p); } };
        V3 lo = v3(1e30, 1e30, 1e30), hi = v3(-1e30, -1e30, -1e30);
        auto grow = [&](V3 p) { lo = v3(std::min(lo.x, p.x), std::min(lo.y, p.y), std::min(lo.z, p.z)); hi = v3(std::max(hi.x, p.x), std::max(hi.y, p.y), std::max(hi.z, p.z)); };
        const V3 blo = v3(rc.box[0] - 0.02, rc.box[1] - 0.02, rc.box[2] - 0.02), bhi = v3(rc.box[3] + 0.02, rc.box[4] + 0.02, rc.box[5] + 0.02);
        auto inBox = [&](V3 p) { return p.x >= blo.x && p.y >= blo.y && p.z >= blo.z && p.x <= bhi.x && p.y <= bhi.y && p.z <= bhi.z; };
        bool round2 = false;
        double mx0 = 1e30, mx1 = -1e30; Places all(1e-4);     // the whole model: from end to end, and how many places
        for (const V3& p : s.pos) { mx0 = std::min(mx0, p.x); mx1 = std::max(mx1, p.x); if (!all.Has(p)) all.Add(p); }
        // some of the model, and not from end to end: an attachment, not the whole gun come out different
        auto some = [&] { return pts.size() >= 8 && pts.size() * 4 <= all.n * 3 && hi.x - lo.x <= 0.85 * (mx1 - mx0); };
        if (pi == PART_BLHANDLE) {
            // DC-17m blaster left-side charging handle (RCR: 36 disjoint tris in sec 2, box ~x=16.60..17.82 y=-5.29..-3.26 z=9.79..12.59).
            // Matches only when every triangle touching the box lies completely inside it (partial == 0).
            int inTris = 0, partial = 0;
            V3 bLo = v3(1e30, 1e30, 1e30), bHi = v3(-1e30, -1e30, -1e30);
            for (size_t sc = 0; sc < s.sec.size(); ++sc) {
                const StaticMesh::Sec& sec = s.sec[sc];
                for (int t = 0; t < sec.nTris; ++t) {
                    int hits = 0;
                    V3 tp[3];
                    for (int j = 0; j < 3; ++j) {
                        tp[j] = s.pos[s.idx[sec.first + t * 3 + j]];
                        if (inBox(tp[j])) ++hits;
                    }
                    if (hits == 3) {
                        ++inTris;
                        for (int j = 0; j < 3; ++j) {
                            bLo = v3(std::min(bLo.x, tp[j].x), std::min(bLo.y, tp[j].y), std::min(bLo.z, tp[j].z));
                            bHi = v3(std::max(bHi.x, tp[j].x), std::max(bHi.y, tp[j].y), std::max(bHi.z, tp[j].z));
                        }
                    } else if (hits > 0) {
                        ++partial;
                    }
                }
            }
            if (inTris > 0 && partial == 0) {
                PartPts& o = a.part[pi];
                o.p = nullptr; o.n = 0; o.boxOnly = true;
                double b[6] = { bLo.x, bLo.y, bLo.z, bHi.x, bHi.y, bHi.z };
                for (int k = 0; k < 6; ++k) o.box[k] = (float)(floor(b[k] * 100.0 + 0.5) / 100.0);
                ALOG("Game art: DC-17m blaster charging handle matched (%d tris, box %.2f..%.2f / %.2f..%.2f / %.2f..%.2f)",
                     inTris, o.box[0], o.box[3], o.box[1], o.box[4], o.box[2], o.box[5]);
                return true;
            }
            ALOG("Game art: DC-17m blaster charging handle not separate (in=%d partial=%d) - active handle reload off", inTris, partial);
            return false;
        }
        // (By Charliyo.) The Remaster's sniper module, anti-armour launcher and blaster barrel each are a mesh section of their
        // own, the one furthest forward. Its box (but the cell's) is kept with boxOnly: main.cpp tells the section by it.
        auto sectionBox = [&]() -> bool {
            if (!s_moddedCompat || s.sec.size() < 2) return false;
            const double minHiX = pi == PART_SNIPER ? 50.0 : pi == PART_AA ? 38.0 : 36.0;
            int bestSec = -1; V3 bl = v3(0, 0, 0), bh = v3(0, 0, 0);
            for (size_t sc = 0; sc < s.sec.size(); ++sc) {
                V3 sLo = v3(1e30, 1e30, 1e30), sHi = v3(-1e30, -1e30, -1e30);
                for (const Piece& p : Pieces(s, (int)sc)) {
                    if (CellPiece(p.lo, p.hi)) continue;
                    sLo = v3(std::min(sLo.x, p.lo.x), std::min(sLo.y, p.lo.y), std::min(sLo.z, p.lo.z));
                    sHi = v3(std::max(sHi.x, p.hi.x), std::max(sHi.y, p.hi.y), std::max(sHi.z, p.hi.z));
                }
                if (sHi.x > minHiX && (bestSec < 0 || sHi.x > bh.x)) { bestSec = (int)sc; bl = sLo; bh = sHi; }
            }
            if (bestSec < 0) return false;
            if (bh.x - bl.x > 0.85 * (mx1 - mx0)) {           // (v171: the whole gun, from end to end, is no attachment)
                ALOG("Game art: part %d of %s: its forward section is the whole gun - not taken", pi, rc.mesh); return false;
            }
            PartPts& o = a.part[pi];
            o.p = nullptr; o.n = 0; o.boxOnly = true;
            const double b[6] = { bl.x, bl.y, bl.z, bh.x, bh.y, bh.z };
            for (int k = 0; k < 6; ++k) o.box[k] = (float)(floor(b[k] * 100.0 + 0.5) / 100.0);
            ALOG("Game art: part %d of %s matched via section %d box (%.2f..%.2f / %.2f..%.2f / %.2f..%.2f, %d tris)",
                 pi, rc.mesh, bestSec, o.box[0], o.box[3], o.box[1], o.box[4], o.box[2], o.box[5], s.sec[bestSec].nTris);
            return true;
        };
        if (rc.rule == PR_MODULE) {
            // a piece is the module's when at most a quarter of its vertices are where the blaster model has one (and
            // it isn't the power cell's). (v170) A mod's two models of the same gun needn't agree to the thousandth: if
            // that finds no attachment, looser each time; and last, the pieces that stick out of the blaster's own outline.
            if (!haveBlaster) return false;
            static const double kLoose[] = { 0.001, 0.02, 0.1, 0.3, 0.0 };
            for (double e : kLoose) {
                pts.clear(); seen = Places(1e-4); lo = v3(1e30, 1e30, 1e30); hi = v3(-1e30, -1e30, -1e30);
                Places bl(e > 0 ? e : 1.0);
                if (e > 0) for (const V3& p : blaster.pos) bl.Add(p);
                for (size_t sc = 0; sc < s.sec.size(); ++sc)
                    for (const Piece& p : Pieces(s, (int)sc)) {
                        if (CellPiece(p.lo, p.hi)) continue;
                        if (e > 0) {
                            int shared = 0;
                            for (int v : p.v) if (bl.Has(s.pos[v])) ++shared;
                            if (shared * 4 > (int)p.v.size()) continue;
                        } else if (p.hi.x < bHi.x + 0.5 && p.hi.z < bHi.z + 0.5 && p.lo.z > bLo.z - 0.5) continue;
                        for (int v : p.v) { add(s.pos[v]); grow(s.pos[v]); }
                    }
                if (e == kLoose[0] && (int)pts.size() != rc.n && sectionBox()) return true;
                if ((int)pts.size() == rc.n || some()) {
                    if (e != kLoose[0]) ALOG("Game art: %s's attachment found another way (%g: a mod's model?)", rc.mesh, e);
                    break;
                }
            }
            round2 = true;
        } else if (rc.rule == PR_BARREL) {
            // the pieces of the barrel's own material (but the cell's); its places that aren't the core's too
            if (s.sec.size() < 2) { ALOG("Game art: %s is all one material here (a mod's model?) - its barrel stays on it", rc.mesh); return false; }
            Places core(0.001);
            const StaticMesh::Sec& c1 = s.sec[1];
            for (int i = 0; i < c1.nTris * 3; ++i) core.Add(s.pos[s.idx[c1.first + i]]);
            for (const Piece& p : Pieces(s, 0)) {
                if (CellPiece(p.lo, p.hi)) continue;
                for (int v : p.v) { grow(s.pos[v]); if (!core.Has(s.pos[v])) add(s.pos[v]); }
            }
            round2 = true;
        } else if (rc.rule == PR_PIECES) {
            for (size_t sc = 0; sc < s.sec.size(); ++sc)
                for (const Piece& p : Pieces(s, (int)sc))
                    if (inBox(p.lo) && inBox(p.hi) && p.hi.x >= rc.minHiX) for (int v : p.v) { add(s.pos[v]); grow(s.pos[v]); }
        } else {
            for (size_t sc = 0; sc < s.sec.size(); ++sc)
                for (int i = 0; i < s.sec[sc].nTris * 3; ++i) { V3 q = s.pos[s.idx[s.sec[sc].first + i]]; if (inBox(q)) { add(q); grow(q); } }
        }
        const int cnt = (int)pts.size();
        bool fits = cnt == rc.n;
        if (!fits) {
            if (rc.rule == PR_BARREL && sectionBox()) return true;
            // A mod's model. The DC-17m's attachments are told from what the blaster hasn't got, which holds for another
            // model of them too - as long as that's an attachment, not the whole gun come out different: some of the model,
            // and not from end to end. The other parts are boxes measured on the game's own models: those guns stay whole.
            fits = round2 && some();
            ALOG("Game art: part %d of %s came out with %d points (the game's own has %d: a mod's model?)%s", pi, rc.mesh, cnt, rc.n,
                 fits ? " - used as it is" : " - that gun is drawn whole");
        }
        if (fits && used + cnt > cap) ALOG("Game art: part %d of %s has too many points (%d)", pi, rc.mesh, cnt);
        if (!fits || used + cnt > cap) return false;
        PartPts& o = a.part[pi];
        for (int i = 0; i < cnt; ++i) Put3(a.partPt[used + i], pts[i]);
        o.p = &a.partPt[used]; o.n = cnt; o.boxOnly = false; used += cnt;
        double b[6] = { lo.x, lo.y, lo.z, hi.x, hi.y, hi.z };
        for (int k = 0; k < 6; ++k) o.box[k] = (float)(round2 ? floor(b[k] * 100.0 + 0.5) / 100.0 : b[k]);   // (a module's: to the hundredth, as
        return true;                                                                                       //  RCVR placed them by)
    };
    for (int pi = 0; pi < PART_N; ++pi) { a.part[pi] = PartPts(); if (part(pi)) ++made; }
    // the heavy repeater's counter: its model's own display (its first material: three digits, two triangles each, the
    // ones first), a little out from the gun
    StaticMesh tr;
    if (!ReadStaticMesh(sm, "TrandoshanRifle", tr) || tr.sec.empty() || tr.sec[0].nTris != 6) { ALOG("Game art: the heavy repeater's counter can't be read"); return made > 0; }
    for (int t = 0; t < 6; ++t) {
        CtrTri& o = a.ctrTranRifle[t];
        int j = 0;
        for (int c : { 1, 0, 2 }) {
            int i = tr.idx[tr.sec[0].first + t * 3 + c];
            Put3(o.p[j], Mirror(tr.pos[i] + tr.nrm[i] * 0.03));
            o.uv[j][0] = tr.uv[i * 2]; o.uv[j][1] = tr.uv[i * 2 + 1];
            ++j;
        }
        o.ch = (unsigned char)(2 - t / 2); o.part = 0;
    }
    return true;
}

// ---- the sniper scope's overlay (framefx.utx FBFX.SniperOverlay): its colour added to the view, and how bright the
// view stays under it - the game's darkening outside the clear circle, eased in over its soft edge
bool MakeScope(const Package& fx, Art& a)
{
    Image img;
    if (!ReadTexture(fx, "FBFX", "SniperOverlay", img, kScopeOvW, kScopeOvH)) return false;
    for (int i = 0; i < kScopeOvW * kScopeOvH; ++i) {
        const uint8_t* c = &img.px[(size_t)i * 4];
        double t = (c[3] - 25.0) / 170.0; t = t < 0 ? 0 : t > 1 ? 1 : t;
        double s = t * t * (3 - 2 * t);
        int al = (int)nearbyint(255.0 * (0.32 + 0.68 * s));
        a.scopeOv[i] = ARGB(c[0], c[1], c[2], al);
    }
    return true;
}

// ---- the guns' undersides (art.h GunUnder): where your other hand goes when it holds a gun from below. RCVR used to
// take the lowest vertex near that point along the barrel - but a long flat face has vertices only at its ends, so near
// the middle of one the nearest vertices could be the top of the gun, or inside it: the hand ended up in the gun. From
// the triangles instead: at each step along the barrel, the lowest point where the surface crosses that cross-section,
// within a narrow band either side of the centre line (the middle of the muzzle end, across); then the lowest within a
// couple of units either way, so a hollow in one cross-section (a slot, an open port) doesn't lift the hand into it.
static bool MakeUnders(const Package& sm, Art& a)
{
    static const char* const kGuns[kNumUnder] = { "DC17mBlaster", "DC17mSniper", "DC17mAntiArmor", "DC15Pistol", "DC15Blaster",
        "TrandoshanUzi", "TrandoshanShotgun", "TrandoshanRifle", "TrandoshanConc", "WookieeRocket", "WookieeBow", "EliteBeam" };
    a.nUnder = 0;
    for (const char* name : kGuns) {
        StaticMesh s;
        if (!ReadStaticMesh(sm, name, s) || s.pos.empty() || s.idx.size() < 3) { ALOG("Game art: %s's underside can't be read", name); continue; }
        float x0 = 1e9f, x1 = -1e9f;
        for (const V3& v : s.pos) { x0 = fminf(x0, v.x); x1 = fmaxf(x1, v.x); }
        const float L = x1 - x0;
        if (!(L > 2.0f)) continue;
        float fy0 = 1e9f, fy1 = -1e9f;                     // the muzzle end, across: the centre line
        for (const V3& v : s.pos) if (v.x > x1 - 0.15f * L) { fy0 = fminf(fy0, v.y); fy1 = fmaxf(fy1, v.y); }
        GunUnder& u = a.under[a.nUnder];
        snprintf(u.mesh, sizeof(u.mesh), "%s", name);
        u.x0 = x0; u.yc = 0.5f * (fy0 + fy1);
        u.n = kUnderMax; u.step = L / (float)(kUnderMax - 1);
        if (u.step < 0.25f) { u.step = 0.25f; u.n = (int)(L / 0.25f) + 1; if (u.n > kUnderMax) u.n = kUnderMax; }
        std::vector<float> raw((size_t)u.n, 1e9f);
        for (int i = 0; i < u.n; ++i) {
            const float x = x0 + (float)i * u.step;
            for (float band : { 3.0f, 6.0f }) {
                if (raw[i] < 1e8f) break;
                for (size_t t = 0; t + 2 < s.idx.size(); t += 3) {
                    const int ix[3] = { s.idx[t], s.idx[t + 1], s.idx[t + 2] };
                    if (ix[0] < 0 || ix[1] < 0 || ix[2] < 0 || ix[0] >= (int)s.pos.size() || ix[1] >= (int)s.pos.size() || ix[2] >= (int)s.pos.size()) continue;
                    for (int e = 0; e < 3; ++e) {
                        const V3& A = s.pos[ix[e]]; const V3& B = s.pos[ix[(e + 1) % 3]];
                        if ((A.x - x) * (B.x - x) > 0.0f || A.x == B.x) continue;
                        const float f = (x - A.x) / (B.x - A.x), y = A.y + (B.y - A.y) * f, z = A.z + (B.z - A.z) * f;
                        if (fabsf(y - u.yc) <= band && z < raw[i]) raw[i] = z;
                    }
                }
            }
        }
        int have = 0;
        for (float r : raw) if (r < 1e8f) ++have;
        if (have < u.n / 4) { ALOG("Game art: %s's underside can't be made (only %d of %d places)", name, have, u.n); continue; }
        for (int i = 0; i < u.n; ++i) {                    // a gap: the nearest place either way that has one
            if (raw[i] < 1e8f) continue;
            for (int d = 1; d < u.n; ++d) {
                if (i - d >= 0 && raw[i - d] < 1e8f && (i + d >= u.n || raw[i + d] > 1e8f || raw[i - d] < raw[i + d])) { raw[i] = raw[i - d]; break; }
                if (i + d < u.n && raw[i + d] < 1e8f) { raw[i] = raw[i + d]; break; }
            }
        }
        const int w = (int)ceilf(2.0f / u.step);           // the lowest within two units either way
        for (int i = 0; i < u.n; ++i) {
            float lo = raw[i];
            for (int j = i - w; j <= i + w; ++j) if (j >= 0 && j < u.n && raw[j] < lo) lo = raw[j];
            u.z[i] = lo;
        }
        ++a.nUnder;
    }
    return a.nUnder > 0;
}

}   // namespace

int Art_Load(const char* gameData, Art& out, ArtLogFn log, bool moddedCompat)
{
    s_log = log;
    s_moddedCompat = moddedCompat;
    std::string root = gameData ? gameData : "";
    if (!root.empty() && root.back() != '/' && root.back() != '\\') root += '/';
    Package anim, tex, pick, fx, sm;
    bool okA = anim.Open(root + "Animations/hudarms.ukx"), okT = tex.Open(root + "Textures/hudarmstextures.utx");
    bool okP = pick.Open(root + "Textures/pickuptextures.utx"), okF = fx.Open(root + "Textures/framefx.utx");
    bool okS = sm.Open(root + "StaticMeshes/weapons.usx");
    if (!okA) ALOG("Game art: %sAnimations/hudarms.ukx can't be read", root.c_str());
    if (!okT) ALOG("Game art: %sTextures/hudarmstextures.utx can't be read", root.c_str());
    if (!okP) ALOG("Game art: %sTextures/pickuptextures.utx can't be read", root.c_str());
    if (!okF) ALOG("Game art: %sTextures/framefx.utx can't be read", root.c_str());
    if (!okS) ALOG("Game art: %sStaticMeshes/weapons.usx can't be read", root.c_str());
    ALOG("Game art: files (version, bytes): hudarms %d, %ld; hudarmstextures %d, %ld; pickuptextures %d, %ld; framefx %d, %ld; weapons %d, %ld",
         anim.ver, anim.size, tex.ver, tex.size, pick.ver, pick.size, fx.ver, fx.size, sm.ver, sm.size);
    int got = 0;
    // (v170) Each piece on its own: one too big for the memory left used to take every other with it, the ones read too.
    auto make = [&](int bit, const char* what, const std::function<bool()>& f) {
        try { if (f()) got |= bit; }
        catch (...) { ALOG("Game art: not enough memory to read the %s", what); }
    };
    SkelMesh hands; HandPoses hp;
    bool okH = false;
    make(0, "commando's hand", [&] { return okH = okA && ReadSkelMesh(anim, "HudArmsHands", hands) && ReadHandPoses(anim, hands, hp); });
    if (okA && !okH) ALOG("Game art: the commando's hand (HudArmsHands) can't be read");
    make(ART_GLOVE, "glove", [&] { return okH && okT && MakeGlove(tex, hands, hp, out); });
    make(ART_GRIPS, "grip hands", [&] { return okH && MakeGrips(anim, hp, out); });
    make(ART_DISPLAYS, "ammo counters", [&] { return okA && okT && MakeDisplays(anim, tex, out); });
    make(ART_CELLS, "power cells", [&] { return okA && MakeCells(anim, tex, out); });
    make(ART_ROUND, "anti-armour round", [&] { return okS && okP && MakeRound(sm, pick, out); });
    make(ART_TRMAGS, "Trandoshan magazines", [&] { return okA && okT && okS && MakeTrMags(anim, tex, sm, out); });
    make(ART_SCOPE, "scope overlay", [&] { return okF && MakeScope(fx, out); });
    make(ART_PARTS, "gun parts", [&] { return okS && MakeParts(sm, out); });
    make(ART_UNDER, "gun undersides", [&] { return okS && MakeUnders(sm, out); });
    return got;
}

// ============================================================ in the game: read once, on a thread of its own
#ifdef _WIN32
#include <windows.h>
void Log(const char* fmt, ...);                           // main.cpp
const char* RCVR_Dir();                                   // main.cpp: the game's System folder (ends in a backslash)
bool RCVR_ModdedAssetCompat();                            // main.cpp: g_cfg.moddedAssetCompat
static volatile LONG g_artState = 0;                      // 0 not started, 1 reading, 2 done
static volatile LONG g_artGot = 0;
static DWORD WINAPI ArtMain(LPVOID)
{
    DWORD t0 = GetTickCount();
    char root[MAX_PATH];
    snprintf(root, sizeof(root), "%s..\\", RCVR_Dir());
    int got = 0;
    bool compat = RCVR_ModdedAssetCompat();
    Log("Game art: modded asset compatibility %s (ModdedAssetCompat=%d)", compat ? "on" : "off (strict stock)", compat ? 1 : 0);
    try { got = Art_Load(root, g_art, Log, compat); }
    catch (...) { Log("Game art: not enough memory to read it"); }   // (a pack's huge textures, in the game's 2 GB)
    const char* names[9] = { "glove", "grip hands", "ammo counters", "power cells", "anti-armour round", "Trandoshan magazines", "scope overlay",
                             "gun parts", "gun undersides" };
    char miss[256] = "";
    for (int i = 0; i < 9; ++i) if (!(got & (1 << i))) { strncat(miss, miss[0] ? ", " : "", sizeof(miss) - strlen(miss) - 1); strncat(miss, names[i], sizeof(miss) - strlen(miss) - 1); }
    if (got == ART_ALL) Log("Game art: everything read from the game's own files (%lu ms)", GetTickCount() - t0);
    else Log("Game art: read from the game's own files in %lu ms - missing: %s (drawn without)", GetTickCount() - t0, miss);
    MemoryBarrier();
    InterlockedExchange(&g_artGot, got);
    InterlockedExchange(&g_artState, 2);
    return 0;
}
void Art_Start()
{
    if (InterlockedCompareExchange(&g_artState, 1, 0) != 0) return;
    HANDLE h = CreateThread(nullptr, 1024 * 1024, ArtMain, nullptr, 0, nullptr);
    if (h) CloseHandle(h); else ArtMain(nullptr);
}
int Art_Ready()
{
    if (g_artState != 2) return 0;
    MemoryBarrier();
    return (int)g_artGot;
}
#endif
