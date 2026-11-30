// RCVR - per-eye projection for vertex-shader draws.
//
// Republic Commando draws much of its world with vertex shaders, which compute the screen position
// themselves and ignore the projection matrix RCVR rewrites for each eye. d3d8to9 turns every D3D8
// shader into vs_1_1 assembly text before assembling it, so RCVR edits that text: the shader writes
// its position into a spare temp register instead of oPos, and three added instructions apply the
// same 2D remap RCVR uses for fixed-function draws, from constant c200 (kx, ky, ox, oy):
//     oPos.xy = pos.xy * (kx, ky) + pos.w * (ox, oy),  oPos.zw = pos.zw
// c200 = (1, 1, 0, 0) leaves the shader exactly as it was. (c95 was tried first, but the game uses
// all 96 of the vs_1_1 constants; current GPUs have 256, and the game never touches the upper ones.)
#include "common.h"
#include <string>
#include <regex>

static int g_vsPatched = 0, g_vsSkipped = 0;

int g_vsRemapReg = 200;          // constant register used for the remap
int g_vsMaxConst = 0;            // device limit (set at CreateDevice)

void RCVR_PatchFailed(const char* err)
{
    static int n = 0;
    if (n++ < 3) Log("Vertex shader patch did not assemble (%s) - that shader keeps the normal view", err ? err : "?");
}

bool RCVR_PatchVertexShader(std::string& src, size_t instructionCount)
{
    if (src.find("oPos") == std::string::npos) return false;
    // Patched even while ExactProjection is off (c200 then holds the identity), so it can be switched on live.
    if (g_vsMaxConst && g_vsMaxConst <= g_vsRemapReg) { if (g_vsSkipped++ == 0) Log("GPU has only %d shader constants - shader-drawn objects keep the normal view", g_vsMaxConst); return false; }
    std::string creg = "c" + std::to_string(g_vsRemapReg);
    const char* why = nullptr;
    // constant register c95 must be free
    if (std::regex_search(src, std::regex("\\b" + creg + "\\b"))) why = "uses the remap register";
    // a spare temp register
    bool used[12] = {};
    std::smatch m;
    std::string::const_iterator it = src.cbegin();
    std::regex rr("\\br([0-9]+)\\b");
    while (std::regex_search(it, src.cend(), m, rr)) {
        int n = atoi(m[1].str().c_str());
        if (n >= 0 && n < 12) used[n] = true;
        it = m.suffix().first;
    }
    int t = -1;
    for (int i = 11; i >= 0; --i) if (!used[i]) { t = i; break; }
    if (!why && t < 0) why = "no spare register";
    if (!why && instructionCount + 3 > 128) why = "too many instructions";
    if (why) {
        if (g_vsSkipped++ < 5) Log("Vertex shader left unpatched (%s) - it will not get the exact per-eye view", why);
        return false;
    }
    std::string r = "r" + std::to_string(t);
    src = std::regex_replace(src, std::regex("\\boPos\\b"), r);
    // append after the last instruction line
    std::string tail =
        "    mul " + r + ".xy, " + r + ", " + creg + " /* RCVR per-eye remap */\n"
        "    mad oPos.xy, " + r + ".w, " + creg + ".zwzw, " + r + "\n"
        "    mov oPos.zw, " + r + "\n";
    if (!src.empty() && src.back() != '\n') src += '\n';
    src += tail;
    if (g_vsPatched++ < 3) Log("Vertex shader patched for the per-eye view (temp %s, %s)", r.c_str(), creg.c_str());
    return true;
}

int VSPatch_Count() { return g_vsPatched; }
