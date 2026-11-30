// RCVR - parts of the game's own sounds, played through Windows' wave-out mixer.
//
// The game plays a sound only whole, from its start. Most guns' reload foley comes in parts (one sound per step of
// the animation) and physical reloading plays each part when you do that step. The Trandoshan SMG's reload is one
// recording of its whole animation (latch up with a hiss of hydraulics, clip out, clip in, latch down), so the parts
// are cut out of it here: the sound is read from the game's own package on disk (GameData\Sounds), and each part is
// played on its own little wave-out voice at the game's sound volume (system.ini [ALAudio.ALAudioSubsystem]
// SoundVolume). The reading (and opening the voices) is done on a thread of its own, so the game never waits for
// the disk. Until it's ready - or if any of it fails, or the sound device does - Audio_Ready is false and the caller
// plays the game's own whole sounds instead.
#ifndef RCVR_AUDIO_TEST
#include "common.h"
#else
#include <strings.h>
#define _stricmp strcasecmp
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <math.h>
#include <string>
#include <vector>
#if defined(_WIN32) && !defined(RCVR_AUDIO_TEST)
#include <mmsystem.h>
#endif

// ---- the package (Unreal Engine 2, as Republic Commando writes it: version 159, fixed-size export offsets)
static uint32_t U32(const uint8_t* p) { return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24); }
static uint16_t U16(const uint8_t* p) { return (uint16_t)(p[0] | (p[1] << 8)); }
// compact index (sign bit, 6 bits, then 7 bits per continuation byte)
static bool CI(const std::vector<uint8_t>& b, size_t& o, int& v)
{
    if (o >= b.size()) return false;
    uint8_t c = b[o++]; bool neg = (c & 0x80) != 0; uint32_t r = c & 0x3F; int sh = 6;
    if (c & 0x40) {
        for (;;) {
            if (o >= b.size() || sh > 27) return false;
            c = b[o++]; r |= (uint32_t)(c & 0x7F) << sh; sh += 7;
            if (!(c & 0x80)) break;
        }
    }
    if (r > 0x7FFFFFFFu) return false;
    v = neg ? -(int)r : (int)r;
    return true;
}
// n more bytes at o (without overflowing)
static bool Has(const std::vector<uint8_t>& b, size_t o, uint64_t n) { return o <= b.size() && n <= (uint64_t)(b.size() - o); }
static bool ReadAt(FILE* f, uint64_t off, void* dst, size_t n)
{
    return off <= 0x7FFFFFFFull && fseek(f, (long)off, SEEK_SET) == 0 && fread(dst, 1, n, f) == n;
}

// The bytes of a RIFF/WAVE file inside the export `objName` (class Sound) of the package at `path`.
bool Audio_ReadPackageWav(const char* path, const char* objName, std::vector<uint8_t>& wav, char* why, int whyLen)
{
    FILE* f = fopen(path, "rb");
    if (!f) { snprintf(why, whyLen, "can't open %s", path); return false; }
    bool ok = false;
    do {
        uint8_t h[40];
        if (!ReadAt(f, 0, h, sizeof(h)) || U32(h) != 0x9E2A83C1u) { snprintf(why, whyLen, "not a package"); break; }
        int ver = U16(h + 4);
        uint32_t nNames = U32(h + 12), oNames = U32(h + 16), nExp = U32(h + 20), oExp = U32(h + 24), nImp = U32(h + 28), oImp = U32(h + 32);
        if (ver < 151 || nNames == 0 || nNames > 200000 || nExp > 200000 || nImp > 200000) { snprintf(why, whyLen, "unexpected package (version %d)", ver); break; }
        if (fseek(f, 0, SEEK_END) != 0) { snprintf(why, whyLen, "can't size it"); break; }
        long fszL = ftell(f);
        if (fszL <= 0) { snprintf(why, whyLen, "can't size it"); break; }
        uint64_t fsz = (uint64_t)fszL;
        // The name, import and export tables sit together after the header (as the game saves its packages): read from
        // the first of them to the end of the last - that one's size reckoned from its count (each entry at its
        // largest) - and if that falls short (long names), once more to the end of the file (64 MB at most).
        uint32_t lo = oNames < oImp ? oNames : oImp; if (oExp < lo) lo = oExp;
        uint32_t hi = oNames > oImp ? oNames : oImp; if (oExp > hi) hi = oExp;
        if (lo < 36 || (uint64_t)hi >= fsz) { snprintf(why, whyLen, "bad table offsets"); break; }
        uint64_t lastEst = hi == oExp ? (uint64_t)nExp * 36u : hi == oImp ? (uint64_t)nImp * 20u : (uint64_t)nNames * 80u;
        uint32_t off = 0, size = 0;
        bool found = false, bad = false;
        for (int attempt = 0; attempt < 2 && !found; ++attempt) {
            uint64_t want = attempt == 0 ? (uint64_t)(hi - lo) + lastEst + 4096u : fsz - lo;
            if (want > fsz - lo) want = fsz - lo;
            if (want > (64ull << 20)) want = 64ull << 20;
            bool whole = want == fsz - lo;
            std::vector<uint8_t> t((size_t)want);
            if (!ReadAt(f, lo, t.data(), t.size())) { snprintf(why, whyLen, "can't read its tables"); bad = true; break; }
            // names
            std::vector<std::string> names; names.reserve(nNames);
            size_t o = oNames - lo; bad = false;
            for (uint32_t i = 0; i < nNames; ++i) {
                int len;
                if (!CI(t, o, len)) { bad = true; break; }
                uint64_t bytes = len < 0 ? (uint64_t)(-(int64_t)len) * 2u : (uint64_t)len;   // (negative: UTF-16)
                if (!Has(t, o, bytes + 4u)) { bad = true; break; }
                std::string s;
                for (uint64_t c = 0; c < bytes; c += (len < 0 ? 2 : 1)) { char ch = (char)t[o + (size_t)c]; if (!ch) break; s += ch; }
                names.push_back(std::move(s));
                o += (size_t)bytes + 4u;                             // the string, then its flags
            }
            if (bad) { snprintf(why, whyLen, "bad name table"); if (whole) break; continue; }
            // imports: the class Sound
            int soundRef = 0;
            o = oImp - lo;
            for (uint32_t i = 0; i < nImp; ++i) {
                int cp, cn, on;
                if (!CI(t, o, cp) || !CI(t, o, cn) || !Has(t, o, 4)) { bad = true; break; }
                o += 4;
                if (!CI(t, o, on)) { bad = true; break; }
                if (on >= 0 && on < (int)names.size() && cn >= 0 && cn < (int)names.size() &&
                    names[on] == "Sound" && names[cn] == "Class") soundRef = -(int)(i + 1);
            }
            if (bad) { snprintf(why, whyLen, "bad import table"); if (whole) break; continue; }
            // exports: the one by that name, of class Sound
            o = oExp - lo;
            for (uint32_t i = 0; i < nExp; ++i) {
                int cls, sup, nm, extra;
                if (!CI(t, o, cls) || !CI(t, o, sup) || !Has(t, o, 4)) { bad = true; break; }
                o += 4;                                             // package
                if (ver >= 159 && !CI(t, o, extra)) { bad = true; break; }
                if (!CI(t, o, nm) || !Has(t, o, 12)) { bad = true; break; }
                o += 4;                                             // flags
                uint32_t sz = U32(&t[o]), of = U32(&t[o + 4]); o += 8;
                if (nm >= 0 && nm < (int)names.size() && _stricmp(names[nm].c_str(), objName) == 0 && (soundRef == 0 || cls == soundRef)) {
                    off = of; size = sz; found = true; break;
                }
            }
            if (bad) { snprintf(why, whyLen, "bad export table"); if (whole) break; continue; }
            if (!found) break;                                      // (read whole: it isn't there)
        }
        if (bad) break;
        if (!found || !size || size > 32u * 1024u * 1024u || (uint64_t)off + size > fsz) { snprintf(why, whyLen, "no sound '%s' in it", objName); break; }
        std::vector<uint8_t> d(size);
        if (!ReadAt(f, off, d.data(), size)) { snprintf(why, whyLen, "can't read the sound"); break; }
        size_t r = 0;
        for (; r + 12 <= d.size(); ++r) if (memcmp(&d[r], "RIFF", 4) == 0 && memcmp(&d[r + 8], "WAVE", 4) == 0) break;
        if (r + 12 > d.size()) { snprintf(why, whyLen, "the sound holds no WAVE data"); break; }
        uint64_t rs = (uint64_t)U32(&d[r + 4]) + 8u;
        if (rs > d.size() - r) rs = d.size() - r;
        wav.assign(d.begin() + r, d.begin() + r + (size_t)rs);
        ok = true;
    } while (false);
    fclose(f);
    return ok;
}

// RIFF/WAVE -> mono 16-bit PCM
bool Audio_DecodeWav(const std::vector<uint8_t>& w, std::vector<int16_t>& pcm, int& rate, char* why, int whyLen)
{
    if (w.size() < 12 || memcmp(&w[0], "RIFF", 4) != 0 || memcmp(&w[8], "WAVE", 4) != 0) { snprintf(why, whyLen, "not a WAVE"); return false; }
    int fmt = 0, ch = 0, bits = 0; rate = 0;
    const uint8_t* data = nullptr; size_t dataLen = 0;
    for (size_t o = 12; o + 8 <= w.size();) {
        uint64_t len = U32(&w[o + 4]);
        if (len > w.size() - o - 8) len = w.size() - o - 8;    // (a chunk running past the end: what there is of it)
        if (memcmp(&w[o], "fmt ", 4) == 0 && len >= 16) {
            fmt = U16(&w[o + 8]); ch = U16(&w[o + 10]); rate = (int)U32(&w[o + 12]); bits = U16(&w[o + 22]);
        } else if (memcmp(&w[o], "data", 4) == 0) { data = &w[o + 8]; dataLen = (size_t)len; }
        o += 8 + (size_t)len + (size_t)(len & 1);
    }
    if (fmt != 1 || (bits != 16 && bits != 8) || ch < 1 || ch > 2 || rate < 4000 || rate > 96000 || !data) {
        snprintf(why, whyLen, "unsupported WAVE (format %d, %d channels, %d bits, %d Hz)", fmt, ch, bits, rate); return false;
    }
    size_t bps = (size_t)(bits / 8) * ch, n = dataLen / bps;
    pcm.resize(n);
    for (size_t i = 0; i < n; ++i) {
        int acc = 0;
        for (int c = 0; c < ch; ++c) {
            const uint8_t* s = data + i * bps + (size_t)c * (bits / 8);
            acc += bits == 16 ? (int16_t)U16(s) : ((int)s[0] - 128) * 256;
        }
        pcm[i] = (int16_t)(acc / ch);
    }
    if (n == 0) snprintf(why, whyLen, "the WAVE is empty");
    return n > 0;
}

#if defined(_WIN32) && !defined(RCVR_AUDIO_TEST)
// ---- loading, on a thread of its own: the sound read and decoded, the game's volume read, the voices opened
struct GameSound {
    std::vector<int16_t> pcm; int rate = 0;
    volatile LONG state = 0;                       // 0 loading, 1 ready, -1 failed (set last, by the loading thread)
    bool told = false;                             // its log line written (by the game's thread: Log isn't shared)
    char name[64] = "", msg[220] = "";
};
static const int kMaxSnds = 8;
static GameSound g_snds[kMaxSnds];
static int       g_numSnds = 0;
static const int kVoices = 4;
struct Voice { HWAVEOUT h = nullptr; WAVEHDR hdr = {}; std::vector<int16_t> buf; int rate = 0; bool queued = false; DWORD endBy = 0; };
static Voice   g_voice[kVoices];
static float   g_gameVolume = 0.5f;               // (read by the start-up step, before any sound is ready)
static volatile LONG g_startup = 0;               // the start-up step (volume, voices): 0 not yet, 1 under way, 2 done
static bool    g_audioDead = false;               // the sound device keeps failing: the game's whole sounds from now on
static int     g_failRun = 0;                     // wave-out failures since a part last played through
static char    g_sndDir[MAX_PATH] = "";

static void ReadGameVolume(char* note, int noteLen)
{
    char sys[MAX_PATH]; snprintf(sys, sizeof(sys), "%s", g_iniPath);
    char* s = strrchr(sys, '\\'); if (s) s[1] = 0;
    strncat(sys, "system.ini", sizeof(sys) - strlen(sys) - 1);
    char v[32] = "";
    GetPrivateProfileStringA("ALAudio.ALAudioSubsystem", "SoundVolume", "", v, sizeof(v), sys);
    float f = v[0] ? (float)atof(v) : 0.5f;
    if (!(f >= 0.0f && f <= 1.0f)) f = 0.5f;
    g_gameVolume = f;
    snprintf(note, noteLen, "; the game's sound volume %.2f%s", f, v[0] ? "" : " (not in its system.ini: its default)");
}
static bool OpenVoice(Voice& v, int rate, MMRESULT* err)
{
    WAVEFORMATEX wf = {};
    wf.wFormatTag = WAVE_FORMAT_PCM; wf.nChannels = 1; wf.nSamplesPerSec = (DWORD)rate;
    wf.wBitsPerSample = 16; wf.nBlockAlign = 2; wf.nAvgBytesPerSec = (DWORD)rate * 2;
    MMRESULT r = waveOutOpen(&v.h, WAVE_MAPPER, &wf, 0, 0, CALLBACK_NULL);
    if (err) *err = r;
    if (r != MMSYSERR_NOERROR) { v.h = nullptr; return false; }
    v.rate = rate; v.queued = false;
    return true;
}
static DWORD WINAPI LoadThread(void* arg)
{
    GameSound& g = *(GameSound*)arg;
    char pkg[MAX_PATH]; snprintf(pkg, sizeof(pkg), "%sgen_sound.uax", g_sndDir);
    std::vector<uint8_t> wav; char why[160] = "";
    DWORD t0 = GetTickCount();
    bool ok = Audio_ReadPackageWav(pkg, g.name, wav, why, sizeof(why)) && Audio_DecodeWav(wav, g.pcm, g.rate, why, sizeof(why));
    if (!ok) {
        snprintf(g.msg, sizeof(g.msg), "Audio: %s from the game's sounds - NOT loaded (%s); the game's whole sounds are used instead", g.name, why);
        InterlockedExchange(&g.state, -1);
        return 0;
    }
    // The start-up step, once, by the first sound read (any other waits for it): the game's volume read and the
    // voices opened ahead of the first part (opening one can take a moment). No sound is ready before it's done, so
    // the game's thread never touches the voices while this one does.
    char vol[96] = ""; int opened = -1;
    if (InterlockedCompareExchange(&g_startup, 1, 0) == 0) {
        ReadGameVolume(vol, sizeof(vol));
        opened = 0;
        for (int i = 0; i < kVoices; ++i) if (!g_voice[i].h && OpenVoice(g_voice[i], g.rate, nullptr)) ++opened;
        InterlockedExchange(&g_startup, 2);
    } else while (InterlockedCompareExchange(&g_startup, 2, 2) != 2) Sleep(1);
    snprintf(g.msg, sizeof(g.msg), "Audio: %s read from the game's sounds (%.2f s at %d Hz, %u ms%s%s)", g.name,
             (float)g.pcm.size() / g.rate, g.rate, (unsigned)(GetTickCount() - t0), vol,
             opened == 0 ? "; no wave-out voice opened yet" : "");
    InterlockedExchange(&g.state, 1);
    return 0;
}

// Starts loading one of the game's sounds (once): returns its id (Audio_Ready once it's loaded), or -1.
int Audio_Load(const char* objName)
{
    for (int i = 0; i < g_numSnds; ++i) if (_stricmp(g_snds[i].name, objName) == 0) return g_snds[i].state < 0 ? -1 : i;
    if (g_numSnds >= kMaxSnds) return -1;
    if (!g_sndDir[0]) {
        snprintf(g_sndDir, sizeof(g_sndDir), "%s", g_iniPath);
        char* s = strrchr(g_sndDir, '\\'); if (s) s[1] = 0; else g_sndDir[0] = 0;
        strncat(g_sndDir, "..\\Sounds\\", sizeof(g_sndDir) - strlen(g_sndDir) - 1);
    }
    GameSound& g = g_snds[g_numSnds];
    snprintf(g.name, sizeof(g.name), "%s", objName);
    HANDLE th = CreateThread(nullptr, 256 * 1024, LoadThread, &g, 0, nullptr);
    if (!th) { Log("Audio: %s - NOT loaded (no thread to read it on); the game's whole sounds are used instead", objName); return -1; }
    CloseHandle(th);
    return g_numSnds++;
}
bool Audio_Ready(int id)
{
    if (id < 0 || id >= g_numSnds) return false;
    GameSound& g = g_snds[id];
    LONG st = InterlockedCompareExchange(&g.state, 0, 0);
    if (st != 0 && !g.told) { g.told = true; Log("%s", g.msg); }
    return st == 1 && !g_audioDead;
}

static void VoiceFailed(Voice& v, const char* what, MMRESULT r)
{
    if (v.h) {                                                   // (opened again, on the default device, next time)
        waveOutReset(v.h);                                       // any part on it handed back
        if (v.queued) waveOutUnprepareHeader(v.h, &v.hdr, sizeof(v.hdr));
        waveOutClose(v.h);
    }
    v.h = nullptr; v.queued = false;
    static int logs = 0;
    if (logs++ < 4) Log("Audio: wave-out %s failed (error %u)", what, (unsigned)r);
    if (++g_failRun >= 6 && !g_audioDead) {
        g_audioDead = true;
        Log("Audio: the sound device keeps failing - the game's own whole sounds from now on");
    }
}
static Voice* FreeVoice(int rate)
{
    DWORD now = GetTickCount();
    bool stalled = false;
    for (int i = 0; i < kVoices; ++i) {                                              // a part long overdue: the device
        Voice& v = g_voice[i];                                                       // has stopped (asleep, unplugged)
        if (v.queued && !(*(volatile DWORD*)&v.hdr.dwFlags & WHDR_DONE) && (int)(now - v.endBy) > 0) { VoiceFailed(v, "playback (stalled)", 0); stalled = true; }
    }
    if (stalled) return nullptr;                                                     // (this part: the game's own sound)
    for (int pass = 0; pass < 2; ++pass)
        for (int i = 0; i < kVoices; ++i) {
            Voice& v = g_voice[i];
            if (v.queued && !(*(volatile DWORD*)&v.hdr.dwFlags & WHDR_DONE)) continue;   // still playing
            if (pass == 0 && v.h && v.rate != rate) continue;                        // first, one already open at this rate
            if (v.queued) { waveOutUnprepareHeader(v.h, &v.hdr, sizeof(v.hdr)); v.queued = false; g_failRun = 0; }   // (played: it works)
            if (v.h && v.rate != rate) { waveOutClose(v.h); v.h = nullptr; }
            MMRESULT r = MMSYSERR_NOERROR;
            if (!v.h && !OpenVoice(v, rate, &r)) { VoiceFailed(v, "open", r); return nullptr; }
            return &v;
        }
    return nullptr;                                                                  // all busy: this part is skipped
}

// Plays [t0, t1) seconds of sound `id` at `vol` (times the game's sound volume), with short fades at the cuts.
// false: it couldn't (not loaded, no voice free, the device failing) - the caller plays the game's own sound.
bool Audio_PlayPart(int id, float t0, float t1, float vol)
{
    if (!Audio_Ready(id)) return false;
    GameSound& g = g_snds[id];
    int a = (int)(t0 * g.rate), b = (int)(t1 * g.rate), n = (int)g.pcm.size();
    if (a < 0) a = 0; if (b > n) b = n;
    if (b - a < 16) return true;                                                     // (nothing to it)
    Voice* v = FreeVoice(g.rate);
    if (!v) return false;
    float k = vol * g_gameVolume; if (k > 4.0f) k = 4.0f; if (k < 0.0f) k = 0.0f;
    int len = b - a, fade = g.rate / 160;                                            // ~6 ms
    if (fade * 2 > len) fade = len / 2;
    v->buf.resize((size_t)len);
    for (int i = 0; i < len; ++i) {
        float s = g.pcm[(size_t)(a + i)] * k;
        if (i < fade) s *= (float)i / fade;
        if (i >= len - fade) s *= (float)(len - 1 - i) / fade;
        v->buf[(size_t)i] = (int16_t)(s > 32767.0f ? 32767 : s < -32768.0f ? -32768 : s);
    }
    memset(&v->hdr, 0, sizeof(v->hdr));
    v->hdr.lpData = (LPSTR)v->buf.data(); v->hdr.dwBufferLength = (DWORD)len * 2;
    MMRESULT r = waveOutPrepareHeader(v->h, &v->hdr, sizeof(v->hdr));
    if (r != MMSYSERR_NOERROR) { VoiceFailed(*v, "prepare", r); return false; }
    r = waveOutWrite(v->h, &v->hdr, sizeof(v->hdr));
    if (r != MMSYSERR_NOERROR) { waveOutUnprepareHeader(v->h, &v->hdr, sizeof(v->hdr)); VoiceFailed(*v, "write", r); return false; }
    v->queued = true;
    v->endBy = GetTickCount() + (DWORD)(1000.0 * len / g.rate) + 1000;
    return true;
}
#endif
