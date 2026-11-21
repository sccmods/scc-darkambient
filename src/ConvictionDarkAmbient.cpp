// ConvictionDarkAmbient - Ultimate ASI Loader plugin for Splinter Cell: Conviction (PC, 32-bit).
// Lowers the baked ambient / bounce light of every map while the real lights (the spot and omni
// LightNodes you can shoot out, with their shadow maps) keep their intensity, so shadows go dark.
//
// Builds: retail 1.04 and Ubisoft Connect 2015. Both renderer builds (LeadD3DRender 0x4C097A39 /
// 0x55DB6413, Lead3DEngine 0x4C09786A / 0x55DB6404) have the same sites and the same 795 shaders.
//
// How the game lights a pixel (LeadD3DRender.dll 0x4C097A39 embedded shaders):
//   world ps_3_0:  diffuse = sum(spot/omni/dir lights) + texld(sLightingEnv)   <- baked ambient
//                  + texld(sEnvMap cube) * cEnvCol                             <- baked reflections
//   SH vs_3_0:     o8 (ambient) = SH(cSHParams) * cSHScale  or  cAmbientColor (characters, props)
//
// What the plugin changes:
//   1. Lead3DEngine l3d::Device::CreatePixelShader (+0x155E "call [ecx+1A8h]") is redirected.
//      Every ps_3_0 that samples sLightingEnv / sEnvMap gets "mul rN.xyz, rN, c223.x|y" after the
//      sample (src/PsPatch.h). c223 is unused by all retail pixel shaders.
//   2. IDirect3DDevice9::SetPixelShader (vtable +0x1AC) is wrapped: binding a patched shader
//      uploads c223 = (World, sqrt(Reflections), 0, 1).
//   3. LeadD3DRender VS constant uploads: c15 cSHScale (+0x9325) and c14 cAmbientColor (+0x1CA6B)
//      are scaled by Characters.
//   4. NoCharacterLight: LeadD3DRender +0x1C402 "je +0x1C4F0" after
//      "cmp byte [eax+44h],0" (l3d-char-lighting) becomes a jmp, so the character light block
//      (+0x1C408..) never runs. Live.
// The player's light level for stealth is sampled on the CPU (Lead3DEngine SampleBoneLighting), so
// none of this changes how visible you are to guards.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <math.h>
#include <share.h>
#include "PsPatch.h"
#define SCC_LOG_LOCK  // Log() serialises on g_logLock
#include "scc.h"

using scc::g_log;
using scc::g_logLock;
using scc::g_ini;
using scc::OpenLog;
using scc::Log;
using scc::ReadFloat;
using scc::IniTime;
using scc::WaitModuleReady;
using scc::WriteCodeAtomic;

namespace {

char g_dir[MAX_PATH];

float Clamp(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }

// ---------------------------------------------------------------------------------------------
// Settings (read on the render thread; plain floats, a torn read between two values is harmless)
// ---------------------------------------------------------------------------------------------
volatile float g_world = 1.0f;       // sLightingEnv multiplier
volatile float g_reflections = 1.0f; // sEnvMap multiplier
volatile float g_characters = 1.0f;  // cSHScale / cAmbientColor multiplier
volatile float g_autoBrighten = 1.0f; // share of the auto-exposure brightening kept (1 = vanilla)
volatile bool g_noCharLight = false;
FILETIME g_iniTime{};

void ApplyCharLight();

void LoadSettings(bool log) {
    float world = 1.0f, refl = 1.0f, chars = 1.0f, bright = 1.0f;
    bool noChar = false;
    if (GetPrivateProfileIntA("Ambient", "Enable", 1, g_ini) != 0) {
        world = Clamp(ReadFloat("Ambient", "World", 0.4f), 0.0f, 4.0f);
        refl = Clamp(ReadFloat("Ambient", "Reflections", 0.6f), 0.0f, 4.0f);
        chars = Clamp(ReadFloat("Ambient", "Characters", 0.4f), 0.0f, 4.0f);
        bright = Clamp(ReadFloat("Ambient", "AutoBrighten", 0.0f), 0.0f, 1.0f);
        noChar = GetPrivateProfileIntA("Ambient", "NoCharacterLight", 0, g_ini) != 0;
    }  // Enable = 0: everything 1.0 = vanilla
    g_world = world;
    g_reflections = refl;
    g_characters = chars;
    g_autoBrighten = bright;
    g_noCharLight = noChar;
    ApplyCharLight();
    if (log)
        Log("Settings: World=%.3f Reflections=%.3f Characters=%.3f AutoBrighten=%.3f NoCharacterLight=%d", world,
            refl, chars, bright, noChar);
}

// The watcher thread and Conviction.Sync's ConvictionReload (game thread) both reload: one at a
// time, and again while the file changed during the read, so the last save always wins.
CRITICAL_SECTION g_loadLock;

void Reload(bool log) {
    EnterCriticalSection(&g_loadLock);
    for (int i = 0; i < 4; ++i) {
        FILETIME before{}, after{};
        IniTime(&before);
        LoadSettings(log);
        IniTime(&after);
        g_iniTime = after;
        if (CompareFileTime(&before, &after) == 0) break;
    }
    LeaveCriticalSection(&g_loadLock);
}

// One watcher poll: reloads once the INI time differs and has stayed the same for one poll.
void WatchIni() {
    static FILETIME s_seen{};
    FILETIME t;
    if (!IniTime(&t)) return;
    EnterCriticalSection(&g_loadLock);
    bool changed = CompareFileTime(&t, &g_iniTime) != 0;
    LeaveCriticalSection(&g_loadLock);
    if (!changed) return;
    if (CompareFileTime(&t, &s_seen) != 0) {
        s_seen = t;  // still being written, perhaps
        return;
    }
    Reload(true);
}

// ---------------------------------------------------------------------------------------------
// NoCharacterLight: LeadD3DRender +0x1C402
// ---------------------------------------------------------------------------------------------
constexpr DWORD kRvaCharLight = 0x1C402;
const BYTE kCharLightOrig[6] = {0x0F, 0x84, 0xE8, 0x00, 0x00, 0x00};  // je +0x1C4F0
const BYTE kCharLightSkip[6] = {0xE9, 0xE9, 0x00, 0x00, 0x00, 0x90};  // jmp +0x1C4F0 ; nop
BYTE* volatile g_charSite = nullptr;  // set once the site has been checked
volatile LONG g_charState = 0;        // 1 = patched

// Check and write under the patch lock (callers on two threads).
void ApplyCharLight() {
    BYTE* p = g_charSite;
    if (!p) return;
    scc::PatchLock lock;
    LONG want = g_noCharLight ? 1 : 0;
    if (g_charState == want) return;
    if (!WriteCodeAtomic(reinterpret_cast<DWORD>(p), want ? kCharLightSkip : kCharLightOrig, 6)) {
        Log("VirtualProtect failed at LeadD3DRender+0x%lX", kRvaCharLight);
        return;
    }
    InterlockedExchange(&g_charState, want);
    Log("Character light %s", want ? "off" : "on (vanilla)");
}

void InstallCharLight(HMODULE render) {
    BYTE* p = reinterpret_cast<BYTE*>(render) + kRvaCharLight;
    // mov eax,[eax+8] ; cmp byte [eax+44h],0 ; lea esi,[eax+48h] ; movss [ebp+68h],xmm0 ; mov [ebp+44h],esi
    if (!scc::CheckBytes(reinterpret_cast<DWORD>(p - 18), "8B 40 08 80 78 44 00 8D 70 48 F3 0F 11 45 68 89 75 44") ||
        (memcmp(p, kCharLightOrig, 6) != 0 && memcmp(p, kCharLightSkip, 6) != 0)) {
        Log("Unexpected bytes at LeadD3DRender+0x%lX (character light); NoCharacterLight not installed", kRvaCharLight);
        return;
    }
    {
        scc::PatchLock lock;
        g_charState = memcmp(p, kCharLightSkip, 6) == 0 ? 1 : 0;
        g_charSite = p;
    }
    EnterCriticalSection(&g_loadLock);  // g_noCharLight as the last reload left it
    ApplyCharLight();
    LeaveCriticalSection(&g_loadLock);
}

// Other mods may patch LeadD3DRender pages at the same instant from their own threads, and the
// render thread may already run this code: WriteCodeAtomic takes the shared patch lock (without it
// one mod restores page protection while another is mid-write -> AV) and swaps the bytes in one
// locked write.
bool WriteCode(void* at, const void* bytes, size_t n) {
    return WriteCodeAtomic(reinterpret_cast<DWORD>(at), bytes, n);
}

// "call rel32 ; nop" over a 6-byte "call dword ptr [ecx+disp32]".
bool PatchCall6(BYTE* p, void* stub) {
    BYTE code[6] = {0xE8, 0, 0, 0, 0, 0x90};
    *reinterpret_cast<DWORD*>(code + 1) = reinterpret_cast<DWORD>(stub) - (reinterpret_cast<DWORD>(p) + 5);
    return WriteCode(p, code, sizeof(code));
}

bool IsCallTo(const BYTE* p, void* stub) {
    if (p[0] != 0xE8 || p[5] != 0x90) return false;
    return reinterpret_cast<DWORD>(p) + 5 + *reinterpret_cast<const int*>(p + 1) == reinterpret_cast<DWORD>(stub);
}

// Lead3DEngine.dll build: retail 0x4C09786A, Ubisoft Connect 0x55DB6404 (same code at +0x155E).
int EngineBuild(HMODULE m) {
    return scc::BuildOf(reinterpret_cast<const BYTE*>(m), 0x4C09786A, 0, 0x55DB6404, 0);
}

// ---------------------------------------------------------------------------------------------
// Patched shader set. Insert, remove and clear under g_setLock; lookup lock-free on the render
// thread. A shader leaves the set on its last Release (a tombstone, reused by later inserts), and
// the whole set is cleared when shaders start coming from another device, so device recreations
// never fill it.
// ---------------------------------------------------------------------------------------------
constexpr int kSetSize = 8192;  // power of two; retail has 599 ps_3_0, 341 of them patched
void* const kTomb = reinterpret_cast<void*>(1);
void* volatile g_set[kSetSize];
int g_setUsed = 0;             // slots that are not empty (live + tombstones)
CRITICAL_SECTION g_setLock;
void* g_setDev = nullptr;      // the device the shaders in the set belong to

inline unsigned Hash(void* p) { return (static_cast<unsigned>(reinterpret_cast<uintptr_t>(p)) >> 4) * 2654435761u; }

// False when the set is full: the caller must then not use the patched shader, because only
// shaders in the set get their c223 constant (unset, it would turn the world ambient black).
bool SetInsert(void* p) {
    int tomb = -1;
    for (unsigned i = Hash(p), n = 0; n < kSetSize; ++i, ++n) {
        unsigned k = i & (kSetSize - 1);
        void* cur = g_set[k];
        if (cur == p) return true;
        if (cur == kTomb) {
            if (tomb < 0) tomb = static_cast<int>(k);
            continue;
        }
        if (cur) continue;
        if (tomb >= 0) k = static_cast<unsigned>(tomb);
        else if (g_setUsed >= kSetSize / 2) return false;  // keep probes short: half full at most
        else ++g_setUsed;
        g_set[k] = p;
        return true;
    }
    if (tomb < 0) return false;
    g_set[tomb] = p;
    return true;
}

void SetRemove(void* p) {
    for (unsigned i = Hash(p), n = 0; n < kSetSize; ++i, ++n) {
        unsigned k = i & (kSetSize - 1);
        void* cur = g_set[k];
        if (cur == p) {
            g_set[k] = kTomb;
            return;
        }
        if (cur == nullptr) return;
    }
}

void SetClear() {
    for (int i = 0; i < kSetSize; ++i) g_set[i] = nullptr;
    g_setUsed = 0;
}

bool SetHas(void* p) {
    for (unsigned i = Hash(p), n = 0; n < kSetSize; ++i, ++n) {
        void* cur = g_set[i & (kSetSize - 1)];
        if (cur == p) return true;
        if (cur == nullptr) return false;
    }
    return false;
}

// IUnknown::Release of the pixel shader objects (one vtable per D3D9 implementation), hooked on the
// first patched shader. Under g_setLock: a new shader at the freed address is inserted only after
// the old one is out.
using ReleaseFn = ULONG(__stdcall*)(void*);
struct PsVt {
    void** vt;
    ReleaseFn release;
};
PsVt g_psVts[4] = {};
volatile LONG g_psVtCount = 0;

ULONG __stdcall Hook_PsRelease(void* ps) {
    void** vt = *reinterpret_cast<void***>(ps);
    ReleaseFn orig = nullptr;
    for (LONG i = 0; i < g_psVtCount && !orig; ++i)
        if (g_psVts[i].vt == vt) orig = g_psVts[i].release;
    if (!orig) orig = g_psVts[0].release;  // a vtable copied from a hooked one
    EnterCriticalSection(&g_setLock);
    ULONG n = orig(ps);
    if (n == 0) SetRemove(ps);
    LeaveCriticalSection(&g_setLock);
    return n;
}

// g_setLock held.
void HookPsRelease(void* ps) {
    void** vt = *reinterpret_cast<void***>(ps);
    void* hook = reinterpret_cast<void*>(&Hook_PsRelease);
    if (vt[2] == hook) return;
    for (LONG i = 0; i < g_psVtCount; ++i)
        if (g_psVts[i].vt == vt) return;  // hooked, with another hook stacked on ours
    if (g_psVtCount >= 4) return;
    g_psVts[g_psVtCount] = {vt, reinterpret_cast<ReleaseFn>(vt[2])};
    InterlockedIncrement(&g_psVtCount);
    if (scc::PatchSlot(reinterpret_cast<DWORD>(vt), 8, hook)) Log("Hooked pixel shader Release (vtable %p)", vt);
    else Log("VirtualProtect failed on the pixel shader vtable; released shaders stay in the set");
}

// ---------------------------------------------------------------------------------------------
// D3D9 device hooks
// ---------------------------------------------------------------------------------------------
constexpr DWORD kVfCreatePixelShader = 0x1A8;        // index 106
constexpr DWORD kVfSetPixelShader = 0x1AC;           // index 107
constexpr DWORD kVfSetPixelShaderConstantF = 0x1B4;  // index 109

using CreatePSFn = HRESULT(__stdcall*)(void* dev, const DWORD* code, void** out);
using SetPSFn = HRESULT(__stdcall*)(void* dev, void* ps);
using SetConstFn = HRESULT(__stdcall*)(void* dev, UINT reg, const float* data, UINT count);

template <class F>
inline F VSlot(void* obj, DWORD off) {
    return *reinterpret_cast<F*>(*reinterpret_cast<BYTE**>(obj) + off);
}

SetPSFn g_origSetPS = nullptr;
volatile LONG g_setPSHooked = 0;
volatile LONG g_patched = 0, g_seen = 0, g_failed = 0;

HRESULT __stdcall Hook_SetPixelShader(void* dev, void* ps) {
    HRESULT hr = g_origSetPS(dev, ps);
    if (ps && SetHas(ps)) {
        float v[4] = {g_world, sqrtf(g_reflections), 0.0f, 1.0f};
        VSlot<SetConstFn>(dev, kVfSetPixelShaderConstantF)(dev, pspatch::kConstReg, v, 1);
    }
    return hr;
}

void HookSetPixelShader(void* dev) {
    if (InterlockedCompareExchange(&g_setPSHooked, 1, 0) != 0) return;
    void** slot = reinterpret_cast<void**>(*reinterpret_cast<BYTE**>(dev) + kVfSetPixelShader);
    if (*slot == reinterpret_cast<void*>(&Hook_SetPixelShader)) return;
    g_origSetPS = reinterpret_cast<SetPSFn>(*slot);
    void* hook = reinterpret_cast<void*>(&Hook_SetPixelShader);
    DWORD old;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old)) {
        Log("VirtualProtect failed on the device vtable; world ambient left vanilla");
        g_setPSHooked = 2;
        return;
    }
    InterlockedExchangePointer(slot, hook);
    VirtualProtect(slot, sizeof(void*), old, &old);
    Log("Hooked IDirect3DDevice9::SetPixelShader (device %p, original %p)", dev, g_origSetPS);
}

// Replaces "call dword ptr [ecx+1A8h]" in l3d::Device::CreatePixelShader (same stdcall signature).
HRESULT __stdcall Stub_CreatePixelShader(void* dev, const DWORD* code, void** out) {
    CreatePSFn real = VSlot<CreatePSFn>(dev, kVfCreatePixelShader);
    HookSetPixelShader(dev);
    if (!code || g_setPSHooked != 1) return real(dev, code, out);
    InterlockedIncrement(&g_seen);

    const pspatch::u32* src = reinterpret_cast<const pspatch::u32*>(code);
    pspatch::u32 len = 0;
    __try {
        len = pspatch::Length(src);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        len = 0;
    }
    if (!len) return real(dev, code, out);

    pspatch::u32* buf = static_cast<pspatch::u32*>(HeapAlloc(GetProcessHeap(), 0, pspatch::MaxOut(len) * 4));
    if (!buf) return real(dev, code, out);
    pspatch::Result r = pspatch::Patch(src, len, buf, true, true);
    HRESULT hr;
    if (r.len) {
        hr = real(dev, reinterpret_cast<const DWORD*>(buf), out);
        bool kept = true;
        if (SUCCEEDED(hr) && out && *out) {
            EnterCriticalSection(&g_setLock);
            if (dev != g_setDev) {
                if (g_setDev) Log("Shaders from a new device (%p): patched shader set cleared", dev);
                SetClear();
                g_setDev = dev;
            }
            HookPsRelease(*out);
            kept = SetInsert(*out);
            LeaveCriticalSection(&g_setLock);
        }
        if (!kept) {
            // Set full: a patched shader we cannot track would never get c223. Use the original.
            static volatile LONG s_fullLogged = 0;
            if (InterlockedExchange(&s_fullLogged, 1) == 0)
                Log("Patched shader set is full (%d); further shaders stay vanilla", kSetSize / 2);
            using ReleaseFn = ULONG(__stdcall*)(void*);
            VSlot<ReleaseFn>(*out, 8)(*out);  // IUnknown::Release
            *out = nullptr;
            hr = real(dev, code, out);
        } else if (SUCCEEDED(hr) && out && *out) {
            InterlockedIncrement(&g_patched);
        } else {
            InterlockedIncrement(&g_failed);
            Log("Patched shader rejected (hr %08lX); using the original", hr);
            hr = real(dev, code, out);
        }
    } else {
        hr = real(dev, code, out);
    }
    HeapFree(GetProcessHeap(), 0, buf);
    return hr;
}

// ---------------------------------------------------------------------------------------------
// LeadD3DRender vertex-constant stubs (replace "call dword ptr [ecx+178h]", SetVertexShaderConstantF)
// ---------------------------------------------------------------------------------------------
constexpr DWORD kVfSetVertexShaderConstantF = 0x178;

// c15 cSHScale: x = SH ambient scale (Options +0xB8 * +0xBC).
HRESULT __stdcall Stub_SHScale(void* dev, UINT reg, const float* data, UINT count) {
    float v[4];
    if (count == 1 && data) {
        memcpy(v, data, sizeof(v));
        v[0] *= g_characters;
        data = v;
    }
    return VSlot<SetConstFn>(dev, kVfSetVertexShaderConstantF)(dev, reg, data, count);
}

// c14 cAmbientColor (view +0x62A4): flat ambient for objects without SH.
HRESULT __stdcall Stub_AmbientColor(void* dev, UINT reg, const float* data, UINT count) {
    float v[4];
    if (count == 1 && data) {
        memcpy(v, data, sizeof(v));
        float k = g_characters;
        v[0] *= k;
        v[1] *= k;
        v[2] *= k;
        data = v;
    }
    return VSlot<SetConstFn>(dev, kVfSetVertexShaderConstantF)(dev, reg, data, count);
}

// c4 cLumBlend of the auto-exposure pass (ps 0x25CCA8, set at +0x27654):
//   x = Level Min, y = Level Max (PostOptions +0x68 / +0x6C, floored), z = blend over time.
// The pass takes a histogram percentile luminance L, clamps it to [x, y], blends it and outputs
// exposure = 1 / (1 + c3.x * (L - 1)). L < 1 brightens the frame, so a darker scene raises
// exposure and undoes the darker ambient. Raising x toward 1 caps that brightening; scenes
// brighter than 1 still adapt down exactly as in vanilla.
volatile LONG g_lumLogs = 0;
float g_lastLevelMin = -1.0f, g_lastLevelMax = -1.0f;

HRESULT __stdcall Stub_LumBlend(void* dev, UINT reg, const float* data, UINT count) {
    float v[4];
    if (count == 1 && data) {
        memcpy(v, data, sizeof(v));
        if ((v[0] != g_lastLevelMin || v[1] != g_lastLevelMax) && g_lumLogs < 40) {
            g_lastLevelMin = v[0];
            g_lastLevelMax = v[1];
            InterlockedIncrement(&g_lumLogs);
            Log("Auto exposure: level min %.4f max %.4f blend %.4f", v[0], v[1], v[2]);
        }
        float k = g_autoBrighten;
        if (k < 1.0f && v[0] < 1.0f) {
            v[0] += (1.0f - v[0]) * (1.0f - k);
            if (v[1] < v[0]) v[1] = v[0];
        }
        data = v;
    }
    return VSlot<SetConstFn>(dev, kVfSetPixelShaderConstantF)(dev, reg, data, count);
}

struct VsSite {
    DWORD rva;          // the 6-byte call
    unsigned char reg;  // "push imm8" register just before "push eax"
    DWORD vf;           // device method offset the call uses
    void* stub;
    const char* what;
};
const VsSite kVsSites[] = {
    {0x9325, 0x0F, kVfSetVertexShaderConstantF, reinterpret_cast<void*>(&Stub_SHScale), "VS c15 cSHScale"},
    {0x1CA6B, 0x0E, kVfSetVertexShaderConstantF, reinterpret_cast<void*>(&Stub_AmbientColor), "VS c14 cAmbientColor"},
    {0x27654, 0x04, kVfSetPixelShaderConstantF, reinterpret_cast<void*>(&Stub_LumBlend), "PS c4 cLumBlend (auto exposure)"},
};

// 6A rr push reg ; 50 push eax ; FF 91 <vf> 00 00 call [ecx+vf]
bool VsSiteMatches(const BYTE* base, const VsSite& s) {
    const unsigned char exp[] = {0x6A, s.reg, 0x50, 0xFF, 0x91, static_cast<unsigned char>(s.vf & 0xFF),
                                 static_cast<unsigned char>(s.vf >> 8), 0x00, 0x00};
    return memcmp(base + s.rva - 3, exp, sizeof(exp)) == 0;
}

void InstallVsHooks(HMODULE render) {
    BYTE* base = reinterpret_cast<BYTE*>(render);
    for (const VsSite& s : kVsSites) {
        BYTE* p = base + s.rva;
        if (IsCallTo(p, s.stub)) continue;
        if (!VsSiteMatches(base, s)) {
            Log("Unexpected bytes at LeadD3DRender+0x%lX (%s); not patched", s.rva, s.what);
            continue;
        }
        if (PatchCall6(p, s.stub)) Log("Hooked LeadD3DRender+0x%lX %s", s.rva, s.what);
        else Log("VirtualProtect failed at LeadD3DRender+0x%lX", s.rva);
    }
}

// ---------------------------------------------------------------------------------------------
// Lead3DEngine CreatePixelShader site
// ---------------------------------------------------------------------------------------------
constexpr DWORD kEngineCreatePS = 0x155E;

bool InstallEngineHook() {
    HMODULE eng = GetModuleHandleA("Lead3DEngine.dll");
    if (!eng) {
        Log("Lead3DEngine.dll not loaded; nothing patched");
        return false;
    }
    int eb = EngineBuild(eng);
    if (!eb) {
        Log("Lead3DEngine.dll is an unknown build; world ambient left vanilla");
        return false;
    }
    Log("Lead3DEngine.dll: %s", scc::BuildName(eb));
    BYTE* p = reinterpret_cast<BYTE*>(eng) + kEngineCreatePS;
    void* stub = reinterpret_cast<void*>(&Stub_CreatePixelShader);
    if (IsCallTo(p, stub)) return true;
    // ff 75 08 push [ebp+8] ; 8b 08 mov ecx,[eax] ; 50 push eax ; ff 91 a8 01 00 00
    const unsigned char exp[] = {0xFF, 0x75, 0x08, 0x8B, 0x08, 0x50, 0xFF, 0x91, 0xA8, 0x01, 0x00, 0x00};
    if (memcmp(p - 6, exp, sizeof(exp)) != 0) {
        Log("Unexpected bytes at Lead3DEngine+0x%lX (CreatePixelShader); world ambient left vanilla", kEngineCreatePS);
        return false;
    }
    if (!PatchCall6(p, stub)) {
        Log("VirtualProtect failed at Lead3DEngine+0x%lX", kEngineCreatePS);
        return false;
    }
    Log("Hooked Lead3DEngine+0x%lX l3d::Device::CreatePixelShader", kEngineCreatePS);
    return true;
}

DWORD WINAPI Worker(LPVOID) {
    HMODULE render = nullptr;
    for (int i = 0; i < 60000 && !(render = GetModuleHandleA("LeadD3DRender.dll")); ++i) Sleep(5);
    if (render) WaitModuleReady(render);  // not while the loader is still relocating it
    int rb = render ? scc::RenderBuild(render) : 0;
    if (render && !rb) {
        Log("LeadD3DRender.dll is an unknown build; Characters / AutoBrighten / NoCharacterLight not installed");
    } else if (render) {
        Log("LeadD3DRender.dll: %s", scc::BuildName(rb));
        InstallVsHooks(render);
        InstallCharLight(render);
    } else {
        Log("LeadD3DRender.dll never loaded");
    }

    bool live = GetPrivateProfileIntA("MAIN", "LiveReload", 1, g_ini) != 0;  // without Conviction.Sync
    LONG prevSeen = 0, loggedSeen = 0;
    int quiet = 0;
    for (;;) {
        Sleep(500);
        // Log the shader counts once each burst of shader creation has been quiet for 3 s.
        LONG seen = g_seen;
        quiet = seen == prevSeen ? quiet + 1 : 0;
        prevSeen = seen;
        if (seen != loggedSeen && quiet >= 6) {
            Log("Pixel shaders: %ld created, %ld patched, %ld rejected", seen, g_patched, g_failed);
            loggedSeen = seen;
        }
        if (live) WatchIni();
    }
}

}  // namespace

// Re-reads this mod's INI and applies every setting that can change while the game runs.
// Called by Conviction.Sync on the game thread whenever the INI changes. Returns 1.
// The hooks read the multipliers on every shader bind / constant upload and are installed whether
// or not Enable is on (Enable = 0 just sets them all to 1.0), so nothing is re-patched here.
// Reload() records the INI time, so the LiveReload watcher does not reload again.
extern "C" __declspec(dllexport) int __cdecl ConvictionReload() {
    Reload(false);
    Log("Settings reloaded (Conviction.Sync): World=%.3f Reflections=%.3f Characters=%.3f AutoBrighten=%.3f "
        "NoCharacterLight=%d",
        g_world, g_reflections, g_characters, g_autoBrighten, g_noCharLight);
    return 1;
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID) {
    if (reason != DLL_PROCESS_ATTACH) return TRUE;
    DisableThreadLibraryCalls(module);
    InitializeCriticalSection(&g_logLock);
    InitializeCriticalSection(&g_loadLock);
    InitializeCriticalSection(&g_setLock);
    GetModuleFileNameA(module, g_dir, MAX_PATH);
    if (char* slash = strrchr(g_dir, '\\')) *slash = '\0';
    snprintf(g_ini, sizeof(g_ini), "%s\\ConvictionDarkAmbient.ini", g_dir);
    if (GetPrivateProfileIntA("MAIN", "Log", 1, g_ini) != 0) {
        g_log = OpenLog(g_dir, "ConvictionDarkAmbient");
    }
    Log("ConvictionDarkAmbient loaded (game build: %s)", scc::BuildName(scc::GameBuild()));
    IniTime(&g_iniTime);
    LoadSettings(true);
    // Lead3DEngine is a static import of the exe, so it is mapped already; patch before any
    // shader is created.
    InstallEngineHook();
    if (HANDLE h = CreateThread(nullptr, 0, Worker, nullptr, 0, nullptr)) CloseHandle(h);
    return TRUE;
}
