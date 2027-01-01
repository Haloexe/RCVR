// RCVR - the game's own textures, read at run time from its packages (GameData\Textures\*.utx), for RCVR's own draws.
// Nothing of the game's art is built into RCVR: a texture is looked up by name in its package file the first time it's
// wanted, decoded (DXT1/3/5 or 32-bit), and kept for the device it was made on.
//
// The package format (Unreal Engine 2, as this game writes it): a header, a name table, an import table and an export
// table (at the start of the file in this game's packages), then each object's data. A texture's data is its tagged
// properties (Format, USize, VSize ...) up to "None", then its mipmaps: a count, and for each a lazy array (its end
// position, a count, the bytes) and its size. Only the tables and the one texture's own bytes are read from the file.
#include "common.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

const char* RCVR_Dir();                          // main.cpp: the game's System folder (ends in a backslash)

namespace {
struct Buf { const uint8_t* d; size_t n; };
// A compact index: sign and 6 bits in the first byte, then 7 bits a byte (the fifth byte, if any, all 8).
bool RdCompact(const Buf& b, size_t& p, int& out)
{
    if (p >= b.n) return false;
    uint8_t c = b.d[p++];
    bool neg = (c & 0x80) != 0;
    uint32_t v = c & 0x3F;
    if (c & 0x40) {
        int sh = 6;
        for (int i = 0; i < 4; ++i) {
            if (p >= b.n) return false;
            c = b.d[p++];
            if (i == 3) { v |= (uint32_t)c << sh; break; }
            v |= (uint32_t)(c & 0x7F) << sh; sh += 7;
            if (!(c & 0x80)) break;
        }
    }
    if (v > 0x7FFFFFFFu) return false;               // (never in a real package)
    out = neg ? -(int)v : (int)v;
    return true;
}
bool Rd32(const Buf& b, size_t& p, int& out)
{
    if (p + 4 > b.n || p + 4 < p) return false;
    memcpy(&out, b.d + p, 4); p += 4; return true;
}
struct Exp { int cls, name, size, off; };
// A package's tables (read once): its names, the object name of each import (a class's import names the class), and
// its exports.
struct Pkg {
    char path[MAX_PATH] = "";
    int ver = 0;
    long fileSize = 0;
    char** names = nullptr; int nNames = 0;
    int* impName = nullptr; int nImp = 0;
    Exp* exps = nullptr; int nExp = 0;
    void Clear()
    {
        for (int i = 0; i < nNames; ++i) free(names[i]);
        free(names); free(impName); free(exps);
        names = nullptr; impName = nullptr; exps = nullptr; nNames = nImp = nExp = 0;
    }
    ~Pkg() { Clear(); }
    const char* Name(int i) const { return (i >= 0 && i < nNames) ? names[i] : ""; }
    // The export table's layout differs between this game's packages: try each, keep the one that reads cleanly.
    bool ReadExports(const Buf& b, int count, size_t at)
    {
        for (int extra = 0; extra < 2; ++extra)
            for (int i32 = 1; i32 >= 0; --i32) {
                Exp* e = (Exp*)calloc(count > 0 ? count : 1, sizeof(Exp));
                size_t p = at; bool ok = e != nullptr;
                for (int i = 0; ok && i < count; ++i) {
                    int ci, si, pk, x, on, fl, sz, off = 0;
                    ok = RdCompact(b, p, ci) && RdCompact(b, p, si) && Rd32(b, p, pk) && (!extra || RdCompact(b, p, x)) &&
                         RdCompact(b, p, on) && Rd32(b, p, fl);
                    if (ok && i32) ok = Rd32(b, p, sz) && Rd32(b, p, off);
                    else if (ok) { ok = RdCompact(b, p, sz); if (ok && sz > 0) ok = RdCompact(b, p, off); }
                    ok = ok && on >= 0 && on < nNames && sz >= 0 && off >= 0 && (long long)off + sz <= fileSize && ci >= -nImp && ci <= count;
                    if (ok) e[i] = { ci, on, sz, off };
                }
                if (ok) { exps = e; nExp = count; return true; }
                free(e);
            }
        return false;
    }
    // The tables from the start of the file (`b`: its first bytes). False if they need more of it than `b` holds.
    bool ReadTables(const Buf& b)
    {
        Clear();
        const uint8_t* d = b.d;
        if (b.n < 36) return false;
        uint32_t tag; memcpy(&tag, d, 4);
        if (tag != 0x9E2A83C1u) return false;
        ver = d[4] | (d[5] << 8);
        int nc, no, ec, eo, ic, io;
        memcpy(&nc, d + 12, 4); memcpy(&no, d + 16, 4); memcpy(&ec, d + 20, 4); memcpy(&eo, d + 24, 4); memcpy(&ic, d + 28, 4); memcpy(&io, d + 32, 4);
        if (nc <= 0 || nc > 1000000 || ec < 0 || ec > 1000000 || ic < 0 || ic > 1000000 || no < 36 || eo < 36 || io < 36) return false;
        names = (char**)calloc(nc, sizeof(char*)); if (!names) return false;
        size_t p = (size_t)no;
        for (int i = 0; i < nc; ++i) {
            int len = 0;
            if (ver >= 64) { if (!RdCompact(b, p, len) || len < 0) return false; }
            else { size_t e = p; while (e < b.n && d[e]) ++e; if (e >= b.n) return false; len = (int)(e - p) + 1; }
            if (p + (size_t)len + 4 > b.n) return false;              // (the name, then its flags)
            names[i] = (char*)malloc(len + 1); if (!names[i]) return false;
            memcpy(names[i], d + p, len); names[i][len] = 0; p += len + 4; nNames = i + 1;
        }
        impName = (int*)calloc(ic > 0 ? ic : 1, sizeof(int)); if (!impName) return false;
        p = (size_t)io;
        for (int i = 0; i < ic; ++i) {
            int cp, cn, pk, on;
            if (!RdCompact(b, p, cp) || !RdCompact(b, p, cn) || !Rd32(b, p, pk) || !RdCompact(b, p, on)) return false;
            impName[i] = on; nImp = i + 1;
        }
        return ReadExports(b, ec, (size_t)eo);
    }
    // Open the package and read its tables: from the start of the file, a bigger piece each time until they fit.
    bool Open(const char* file)
    {
        snprintf(path, sizeof(path), "%s", file);
        FILE* f = fopen(path, "rb");
        if (!f) return false;
        fseek(f, 0, SEEK_END); fileSize = ftell(f); fseek(f, 0, SEEK_SET);
        bool ok = false;
        for (long want = 65536; fileSize > 36 && !ok; want *= 4) {
            long n = want < fileSize ? want : fileSize;
            uint8_t* d = (uint8_t*)malloc(n);
            if (!d) break;
            fseek(f, 0, SEEK_SET);
            bool rd = fread(d, 1, n, f) == (size_t)n;
            Buf b = { d, (size_t)n };
            ok = rd && ReadTables(b);
            free(d);
            if (n >= fileSize || !rd) break;
        }
        fclose(f);
        if (!ok) Clear();
        return ok;
    }
    const char* ClassOf(const Exp& e) const
    {
        if (e.cls < 0) return (-e.cls - 1) < nImp ? Name(impName[-e.cls - 1]) : "";
        if (e.cls > 0 && e.cls <= nExp) return Name(exps[e.cls - 1].name);
        return "Class";
    }
    // One export's bytes from the file (malloc'ed; null if unreadable).
    uint8_t* ReadExport(const Exp& e) const
    {
        if (e.size <= 0 || e.size > 128 * 1024 * 1024) return nullptr;
        FILE* f = fopen(path, "rb");
        if (!f) return nullptr;
        uint8_t* d = (uint8_t*)malloc(e.size);
        bool ok = d && fseek(f, e.off, SEEK_SET) == 0 && fread(d, 1, e.size, f) == (size_t)e.size;
        fclose(f);
        if (!ok) { free(d); return nullptr; }
        return d;
    }
};

// ---- decoding (to 8-bit RGBA, straight alpha)
void Rgb565(uint16_t c, uint8_t* o) { o[0] = (uint8_t)(((c >> 11) & 31) * 255 / 31); o[1] = (uint8_t)(((c >> 5) & 63) * 255 / 63); o[2] = (uint8_t)((c & 31) * 255 / 31); }
void ColorBlock(const uint8_t* s, uint8_t pal[4][4], bool dxt1)
{
    uint16_t c0 = s[0] | (s[1] << 8), c1 = s[2] | (s[3] << 8);
    Rgb565(c0, pal[0]); Rgb565(c1, pal[1]); pal[0][3] = pal[1][3] = 255;
    for (int k = 0; k < 3; ++k) {
        if (!dxt1 || c0 > c1) { pal[2][k] = (uint8_t)((2 * pal[0][k] + pal[1][k]) / 3); pal[3][k] = (uint8_t)((pal[0][k] + 2 * pal[1][k]) / 3); }
        else { pal[2][k] = (uint8_t)((pal[0][k] + pal[1][k]) / 2); pal[3][k] = 0; }
    }
    pal[2][3] = 255; pal[3][3] = (!dxt1 || c0 > c1) ? 255 : 0;
}
// 0: decoded; 1: a format RCVR doesn't read; 2: too few bytes for its size.
int Decode(int fmt, int w, int h, const uint8_t* s, int n, uint8_t* out)
{
    if (fmt == 5) {                                           // TEXF_RGBA8 (stored B, G, R, A)
        if ((long long)n < (long long)w * h * 4) return 2;
        for (int i = 0; i < w * h; ++i) { out[i * 4] = s[i * 4 + 2]; out[i * 4 + 1] = s[i * 4 + 1]; out[i * 4 + 2] = s[i * 4]; out[i * 4 + 3] = s[i * 4 + 3]; }
        return 0;
    }
    if (fmt != 3 && fmt != 7 && fmt != 8) return 1;          // TEXF_DXT1 = 3, TEXF_DXT3 = 7, TEXF_DXT5 = 8
    int bs = fmt == 3 ? 8 : 16;
    int bw = (w + 3) / 4, bh = (h + 3) / 4;
    if ((long long)n < (long long)bw * bh * bs) return 2;
    for (int by = 0; by < bh; ++by)
        for (int bx = 0; bx < bw; ++bx) {
            const uint8_t* blk = s + (by * bw + bx) * bs;
            const uint8_t* col = fmt == 3 ? blk : blk + 8;
            uint8_t pal[4][4]; ColorBlock(col, pal, fmt == 3);
            uint32_t idx = col[4] | (col[5] << 8) | (col[6] << 16) | ((uint32_t)col[7] << 24);
            uint8_t al[8] = {}; uint64_t abits = 0;
            if (fmt == 8) {
                al[0] = blk[0]; al[1] = blk[1];
                for (int i = 0; i < 6; ++i) abits |= (uint64_t)blk[2 + i] << (8 * i);
                if (al[0] > al[1]) for (int i = 1; i <= 6; ++i) al[1 + i] = (uint8_t)(((7 - i) * al[0] + i * al[1]) / 7);
                else { for (int i = 1; i <= 4; ++i) al[1 + i] = (uint8_t)(((5 - i) * al[0] + i * al[1]) / 5); al[6] = 0; al[7] = 255; }
            }
            for (int py = 0; py < 4; ++py)
                for (int px = 0; px < 4; ++px) {
                    int x = bx * 4 + px, y = by * 4 + py, i = py * 4 + px;
                    if (x >= w || y >= h) continue;
                    uint8_t* o = out + ((size_t)y * w + x) * 4;
                    const uint8_t* c = pal[(idx >> (2 * i)) & 3];
                    o[0] = c[0]; o[1] = c[1]; o[2] = c[2];
                    if (fmt == 3) o[3] = c[3];
                    else if (fmt == 7) o[3] = (uint8_t)(((blk[i / 2] >> ((i & 1) * 4)) & 15) * 17);
                    else o[3] = al[(abits >> (3 * i)) & 7];
                }
        }
    return 0;
}

// ---- a texture export's mip 0 (`b`: the export's own bytes)
bool ReadTexture(const Pkg& k, const Buf& b, const char* what, int& w, int& h, uint8_t*& rgba)
{
    size_t p = 0, end = b.n;
    int fmt = -1;
    for (;;) {                                                // tagged properties, up to "None"
        int ni; if (!RdCompact(b, p, ni)) return false;
        const char* nm = k.Name(ni);
        if (!strcmp(nm, "None")) break;
        if (p >= end) return false;
        uint8_t info = b.d[p++];
        int type = info & 15, sc = (info >> 4) & 7; bool arr = (info & 0x80) != 0;
        if (type == 10) { int si; if (!RdCompact(b, p, si)) return false; }
        int size;
        static const int kSz[5] = { 1, 2, 4, 12, 16 };
        if (sc < 5) size = kSz[sc];
        else if (sc == 5) { if (p >= end) return false; size = b.d[p++]; }
        else if (sc == 6) { if (p + 2 > end) return false; size = b.d[p] | (b.d[p + 1] << 8); p += 2; }
        else { if (!Rd32(b, p, size)) return false; }
        if (arr && type != 3) { if (p >= end) return false; uint8_t x = b.d[p++]; if (x & 0x80) p += (x & 0x40) ? 3 : 1; }
        if (type == 3) continue;                              // (a bool's value is the array bit)
        if (size < 0 || p > end || (size_t)size > end - p) return false;
        if (!strcmp(nm, "Format") && type == 1 && size == 1) fmt = b.d[p];
        p += size;
    }
    int mips; if (!RdCompact(b, p, mips) || mips < 1 || mips > 16) return false;
    int savedPos, n, mw, mh;
    if (k.ver >= 63 && !Rd32(b, p, savedPos)) return false;   // (the lazy array's end)
    if (!RdCompact(b, p, n) || n <= 0 || p > end || (size_t)n > end - p) return false;
    const uint8_t* data = b.d + p; p += n;
    if (!Rd32(b, p, mw) || !Rd32(b, p, mh) || mw <= 0 || mh <= 0) return false;
    // (v170) a texture pack's: a smaller mip of it, down to 1024 - the digits are a few pixels high, and a 4096 one took
    // 200 MB for a moment
    for (int m = 1; m < mips && (mw > 1024 || mh > 1024); ++m) {
        int pos2, n2, w2, h2; p += 2;                         // (the last one's logarithms)
        if (k.ver >= 63 && !Rd32(b, p, pos2)) break;
        if (!RdCompact(b, p, n2) || n2 <= 0 || p > end || (size_t)n2 > end - p) break;
        const uint8_t* d2 = b.d + p; p += n2;
        if (!Rd32(b, p, w2) || !Rd32(b, p, h2) || w2 != (mw > 1 ? mw / 2 : 1) || h2 != (mh > 1 ? mh / 2 : 1)) break;
        data = d2; n = n2; mw = w2; mh = h2;
    }
    if (mw > 4096 || mh > 4096) { Log("Game textures: %s is too big (%dx%d, no smaller mips)", what, mw, mh); return false; }
    rgba = (uint8_t*)malloc((size_t)mw * mh * 4);
    if (!rgba) return false;
    int r = Decode(fmt, mw, mh, data, n, rgba);
    if (r) {
        free(rgba); rgba = nullptr;
        if (r == 1) Log("Game textures: %s is in format %d, which RCVR doesn't read", what, fmt);
        else Log("Game textures: %s has too few bytes (%d) for %dx%d in format %d", what, n, mw, mh, fmt);
        return false;
    }
    w = mw; h = mh;
    return true;
}

struct Cached { IDirect3DDevice9* dev; char name[64]; IDirect3DTexture9* tex; bool failed; };
Cached g_cache[16];
int    g_nCache = 0;
IDirect3DDevice9* g_lastDev = nullptr;
Pkg    g_pkg;                                    // the last package read (its tables)
bool   g_pkgTried = false, g_pkgOk = false;
char   g_pkgName[64] = "";
// The textures made for another device: let go of them (a new device: they're made again for it when wanted).
void ForgetOtherDevices(IDirect3DDevice9* dev)
{
    int j = 0;
    for (int i = 0; i < g_nCache; ++i) {
        if (g_cache[i].dev == dev) { g_cache[j++] = g_cache[i]; continue; }
        if (g_cache[i].tex) g_cache[i].tex->Release();
    }
    g_nCache = j;
}
const Pkg* OpenPkg(const char* pkg)
{
    if (g_pkgTried && !strcmp(g_pkgName, pkg)) return g_pkgOk ? &g_pkg : nullptr;
    g_pkgTried = true; snprintf(g_pkgName, sizeof(g_pkgName), "%s", pkg);
    char path[MAX_PATH];
    snprintf(path, sizeof(path), "%s..\\Textures\\%s.utx", RCVR_Dir(), pkg);
    g_pkgOk = g_pkg.Open(path);
    if (!g_pkgOk) Log("Game textures: %s can't be read - the guns that need it keep RCVR's own ammo counter", path);
    return g_pkgOk ? &g_pkg : nullptr;
}
}   // namespace

// The texture `name` from GameData\Textures\<pkg>.utx, made into a lit, opaque texture with mipmaps: where its alpha
// is high it's self-lit (the game's displays use their own alpha as the self-illumination mask), elsewhere it's the
// texture's colour dimly lit. Null if it can't be found or read (the log says why, once).
IDirect3DTexture9* GameTex_Lit(IDirect3DDevice9* dev, const char* pkg, const char* name, float ambient)
{
    if (dev != g_lastDev) { ForgetOtherDevices(dev); g_lastDev = dev; }
    for (int i = 0; i < g_nCache; ++i)
        if (!strcmp(g_cache[i].name, name)) return g_cache[i].failed ? nullptr : g_cache[i].tex;
    if (g_nCache >= (int)(sizeof(g_cache) / sizeof(g_cache[0]))) { Log("Game textures: too many wanted - %s isn't read", name); return nullptr; }
    Cached& c = g_cache[g_nCache++];
    c.dev = dev; snprintf(c.name, sizeof(c.name), "%s", name); c.tex = nullptr; c.failed = true;
    const Pkg* k = OpenPkg(pkg);
    if (!k) return nullptr;
    const Exp* e = nullptr;
    for (int i = 0; i < k->nExp; ++i)
        if (!strcmp(k->Name(k->exps[i].name), name) && !strcmp(k->ClassOf(k->exps[i]), "Texture")) { e = &k->exps[i]; break; }
    if (!e) { Log("Game textures: no texture %s in %s.utx", name, pkg); return nullptr; }
    uint8_t* bytes = k->ReadExport(*e);
    if (!bytes) { Log("Game textures: %s couldn't be read from %s.utx", name, pkg); return nullptr; }
    int w = 0, h = 0; uint8_t* rgba = nullptr;
    Buf b = { bytes, (size_t)e->size };
    bool ok = ReadTexture(*k, b, name, w, h, rgba);
    free(bytes);
    if (!ok) { Log("Game textures: %s.%s couldn't be decoded", pkg, name); return nullptr; }
    int levels = 1; for (int s = w > h ? w : h; s > 1; s >>= 1) ++levels;
    IDirect3DTexture9* tex = nullptr;
    if (FAILED(RCVR_MakeTexture(dev, w, h, levels, D3DFMT_A8R8G8B8, &tex))) { free(rgba); Log("Game textures: %s couldn't be made", name); return nullptr; }
    uint32_t* cur = (uint32_t*)malloc((size_t)w * h * 4);
    uint32_t* nxt = (uint32_t*)malloc((size_t)w * h * 4);
    if (!cur || !nxt) { free(cur); free(nxt); tex->Release(); free(rgba); return nullptr; }
    for (int i = 0; i < w * h; ++i) {                        // lit: self-lit by its alpha, the rest dimly lit; opaque
        const uint8_t* s = rgba + (size_t)i * 4;
        float k2 = s[3] / 255.0f; k2 = k2 + (1.0f - k2) * ambient;
        uint32_t r = (uint32_t)(s[0] * k2), g = (uint32_t)(s[1] * k2), bb = (uint32_t)(s[2] * k2);
        cur[i] = 0xFF000000u | (r << 16) | (g << 8) | bb;
    }
    free(rgba);
    int lw = w, lh = h;
    for (int lv = 0; lv < levels; ++lv) {
        D3DLOCKED_RECT lr;
        if (SUCCEEDED(tex->LockRect(lv, &lr, nullptr, 0))) {
            for (int y = 0; y < lh; ++y) memcpy((uint8_t*)lr.pBits + y * lr.Pitch, cur + (size_t)y * lw, lw * 4);
            tex->UnlockRect(lv);
        }
        if (lw == 1 && lh == 1) break;
        int nw = lw > 1 ? lw / 2 : 1, nh = lh > 1 ? lh / 2 : 1;
        for (int y = 0; y < nh; ++y) for (int x = 0; x < nw; ++x) {      // box filter (wrapping: the digits are panned round)
            uint32_t acc[3] = {};
            for (int dy = 0; dy < 2; ++dy) for (int dx = 0; dx < 2; ++dx) {
                uint32_t q = cur[((y * 2 + dy) % lh) * lw + (x * 2 + dx) % lw];
                for (int ch = 0; ch < 3; ++ch) acc[ch] += (q >> (ch * 8)) & 0xFF;
            }
            nxt[y * nw + x] = 0xFF000000u | ((acc[2] / 4) << 16) | ((acc[1] / 4) << 8) | (acc[0] / 4);
        }
        uint32_t* sw = cur; cur = nxt; nxt = sw;
        lw = nw; lh = nh;
    }
    free(cur); free(nxt);
    RCVR_TextureFilled(dev, &tex);
    c.tex = tex; c.failed = false;
    Log("Game textures: %s read from %s.utx (%dx%d) for the ammo counters", name, pkg, w, h);
    return tex;
}
// Let go of every texture made, and of the package read (they're made and read again when next wanted).
void GameTex_Reset()
{
    ForgetOtherDevices(nullptr);
    g_lastDev = nullptr;
    g_pkg.Clear(); g_pkgTried = false; g_pkgOk = false; g_pkgName[0] = 0;
}
// That texture was wanted for the current device and couldn't be made (the gun keeps RCVR's own counter instead).
bool GameTex_Failed(const char* name)
{
    for (int i = 0; i < g_nCache; ++i)
        if (g_cache[i].dev == g_lastDev && !strcmp(g_cache[i].name, name)) return g_cache[i].failed;
    return false;
}
