// Offline test: patch every ps_3_0 embedded in LeadD3DRender.dll and create each one on a real
// D3D9 device (the runtime validates bytecode). Also writes the disassembly of one patched shader.
// Usage: pstest.exe <LeadD3DRender.dll> <out.txt>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d9.h>
#include <d3dcompiler.h>
#include <stdio.h>
#include <stdlib.h>
#include "../src/PsPatch.h"

int main(int argc, char** argv) {
    if (argc < 3) return 2;
    FILE* f = fopen(argv[1], "rb");
    if (!f) return 3;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    unsigned char* d = (unsigned char*)malloc(sz);
    fread(d, 1, sz, f);
    fclose(f);

    WNDCLASSA wc{};
    wc.lpfnWndProc = DefWindowProcA;
    wc.lpszClassName = "pstest";
    RegisterClassA(&wc);
    HWND w = CreateWindowA("pstest", "pstest", WS_OVERLAPPEDWINDOW, 0, 0, 64, 64, 0, 0, 0, 0);
    IDirect3D9* d3d = Direct3DCreate9(D3D_SDK_VERSION);
    D3DPRESENT_PARAMETERS pp{};
    pp.Windowed = TRUE;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp.hDeviceWindow = w;
    IDirect3DDevice9* dev = nullptr;
    HRESULT hr = d3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, w,
                                   D3DCREATE_SOFTWARE_VERTEXPROCESSING, &pp, &dev);
    if (FAILED(hr)) { printf("CreateDevice failed %08lX\n", hr); return 4; }

    FILE* out = fopen(argv[2], "w");
    int total = 0, patched = 0, envMuls = 0, reflMuls = 0, origFail = 0, patchFail = 0, dumped = 0;
    for (long o = 0; o + 8 <= sz; o += 4) {
        pspatch::u32 v;
        memcpy(&v, d + o, 4);
        if (v != pspatch::kPs30) continue;
        // ps_3_0 version token followed by a CTAB comment
        pspatch::u32 c, tag;
        memcpy(&c, d + o + 4, 4);
        if ((c & 0xFFFF) != 0xFFFE) continue;
        memcpy(&tag, d + o + 8, 4);
        if (tag != 0x42415443) continue;
        const pspatch::u32* code = (const pspatch::u32*)(d + o);
        pspatch::u32 len = pspatch::Length(code, (pspatch::u32)((sz - o) / 4));
        if (!len) continue;
        ++total;
        IDirect3DPixelShader9* ps = nullptr;
        if (FAILED(dev->CreatePixelShader((const DWORD*)code, &ps))) { ++origFail; continue; }
        ps->Release();
        pspatch::u32* buf = (pspatch::u32*)malloc(pspatch::MaxOut(len) * 4);
        pspatch::Result r = pspatch::Patch(code, len, buf, true, true);
        if (r.len) {
            ++patched;
            envMuls += r.envMuls;
            reflMuls += r.reflMuls;
            if (FAILED(dev->CreatePixelShader((const DWORD*)buf, &ps))) {
                ++patchFail;
                fprintf(out, "PATCH FAIL at file 0x%lX\n", o);
            } else {
                ps->Release();
            }
            if (dumped < 1 && r.envMuls && r.reflMuls) {
                ID3DBlob* b = nullptr;
                if (SUCCEEDED(D3DDisassemble(buf, r.len * 4, 0, nullptr, &b))) {
                    fprintf(out, "#### patched shader at file 0x%lX\n%s\n", o, (const char*)b->GetBufferPointer());
                    b->Release();
                    ++dumped;
                }
            }
        }
        free(buf);
    }
    printf("ps_3_0: %d, original create failures: %d, patched: %d (env muls %d, refl muls %d), patched create failures: %d\n",
           total, origFail, patched, envMuls, reflMuls, patchFail);
    fclose(out);
    dev->Release();
    d3d->Release();
    return patchFail ? 1 : 0;
}
