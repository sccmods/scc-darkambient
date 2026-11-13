// PsPatch.h - ps_3_0 bytecode patcher shared by ConvictionDarkAmbient and its offline test.
//
// Finds the samplers named sLightingEnv (the level's baked ambient / bounce lighting) and sEnvMap
// (the baked environment cubemap used for reflections) in the shader's CTAB, and after every
// texld / texldl / texldd from one of them appends
//     mul rN.<mask & xyz>, rN, c223.xxxx   (sLightingEnv)
//     mul rN.<mask & xyz>, rN, c223.yyyy   (sEnvMap)
// c223 is unused by every retail pixel shader (highest register used is c182). The mod uploads
// (World, Reflections, 0, 1) into it whenever a patched shader is bound.

#pragma once
#include <string.h>

namespace pspatch {

typedef unsigned int u32;

const u32 kConstReg = 223;
const u32 kEnd = 0x0000FFFF;
const u32 kPs30 = 0xFFFF0300;

enum { kOpMul = 0x05, kOpTexld = 0x42, kOpTexldd = 0x5D, kOpTexldl = 0x5F, kOpComment = 0xFFFE };
enum { kRegTemp = 0, kRegConst = 2, kRegSampler = 10 };

inline u32 RegType(u32 t) { return ((t >> 28) & 7) | ((t >> 8) & 0x18); }
inline u32 RegNum(u32 t) { return t & 0x7FF; }

// Token count of the whole shader including the end token, or 0 if malformed / too long.
inline u32 Length(const u32* code, u32 maxTokens = 1u << 20) {
    u32 i = 1;
    while (i < maxTokens) {
        u32 t = code[i];
        if (t == kEnd) return i + 1;
        u32 op = t & 0xFFFF;
        i += 1 + (op == kOpComment ? ((t >> 16) & 0x7FFF) : ((t >> 24) & 0xF));
    }
    return 0;
}

struct Samplers {
    int env = -1;   // sLightingEnv sampler register
    int refl = -1;  // sEnvMap sampler register
};

// Reads sampler registers by name from the CTAB comment.
inline Samplers FindSamplers(const u32* code, u32 len) {
    Samplers s;
    u32 i = 1;
    while (i < len) {
        u32 t = code[i];
        if (t == kEnd) break;
        u32 op = t & 0xFFFF;
        if (op == kOpComment) {
            u32 n = (t >> 16) & 0x7FFF;
            if (n >= 8 && i + 1 + n <= len && code[i + 1] == 0x42415443 /* 'CTAB' */) {
                const unsigned char* tab = reinterpret_cast<const unsigned char*>(code + i + 2);
                u32 size = (n - 1) * 4;
                u32 hdr[7];
                memcpy(hdr, tab, sizeof(hdr));
                u32 count = hdr[3], info = hdr[4];
                if (info < size && count < 512 && info + count * 20 <= size) {
                    for (u32 k = 0; k < count; ++k) {
                        const unsigned char* ci = tab + info + k * 20;
                        u32 name;
                        unsigned short set, idx;
                        memcpy(&name, ci, 4);
                        memcpy(&set, ci + 4, 2);
                        memcpy(&idx, ci + 6, 2);
                        if (set != 3 || name >= size) continue;  // D3DXRS_SAMPLER
                        const char* nm = reinterpret_cast<const char*>(tab + name);
                        u32 room = size - name;
                        if (room > 13 && memcmp(nm, "sLightingEnv", 13) == 0) s.env = idx;
                        else if (room > 8 && memcmp(nm, "sEnvMap", 8) == 0) s.refl = idx;
                    }
                }
            }
            i += 1 + n;
        } else {
            i += 1 + ((t >> 24) & 0xF);
        }
    }
    return s;
}

struct Result {
    u32 len = 0;      // tokens written to out (0 = shader not patched)
    int envMuls = 0;  // muls inserted after sLightingEnv samples
    int reflMuls = 0; // muls inserted after sEnvMap samples
};

// Upper bound of the patched size in tokens for a shader of `len` tokens.
inline u32 MaxOut(u32 len) { return len + (len / 2) * 4 + 8; }

// out must hold MaxOut(len) tokens. wantEnv / wantRefl select which samplers to patch.
inline Result Patch(const u32* code, u32 len, u32* out, bool wantEnv, bool wantRefl) {
    Result r;
    if (len < 2 || code[0] != kPs30) return r;
    Samplers s = FindSamplers(code, len);
    int env = wantEnv ? s.env : -1, refl = wantRefl ? s.refl : -1;
    if (env < 0 && refl < 0) return r;

    u32 o = 0;
    out[o++] = code[0];
    u32 i = 1;
    while (i < len) {
        u32 t = code[i];
        if (t == kEnd) break;
        u32 op = t & 0xFFFF;
        u32 n = op == kOpComment ? ((t >> 16) & 0x7FFF) : ((t >> 24) & 0xF);
        if (i + 1 + n > len) return Result();
        memcpy(out + o, code + i, (1 + n) * 4);
        o += 1 + n;

        bool tex = op == kOpTexld || op == kOpTexldl || op == kOpTexldd;
        if (tex && !(t & (1u << 28)) && n >= 3) {  // not predicated
            u32 dst = code[i + 1];
            u32 p = i + 2;
            u32 src0 = code[p++];
            if (src0 & (1u << 13)) ++p;  // relative-addressing token
            u32 src1 = p < i + 1 + n ? code[p] : 0;
            int comp = -1;
            if (RegType(src1) == kRegSampler) {
                int sm = static_cast<int>(RegNum(src1));
                if (sm == env) comp = 0;
                else if (sm == refl) comp = 1;
            }
            u32 mask = (dst >> 16) & 7;
            if (comp >= 0 && RegType(dst) == kRegTemp && !(dst & (1u << 13)) && mask) {
                u32 reg = RegNum(dst);
                u32 swz = comp == 0 ? 0x00 : 0x55;
                out[o++] = kOpMul | (3u << 24);
                out[o++] = 0x80000000u | reg | (mask << 16) | (dst & (2u << 20));  // keep _pp only
                out[o++] = 0x80000000u | reg | (0xE4u << 16);
                out[o++] = 0x80000000u | kConstReg | (static_cast<u32>(kRegConst) << 28) | (swz << 16);
                if (comp == 0) ++r.envMuls; else ++r.reflMuls;
            }
        }
        i += 1 + n;
    }
    if (r.envMuls + r.reflMuls == 0) return Result();
    out[o++] = kEnd;
    r.len = o;
    return r;
}

}  // namespace pspatch
