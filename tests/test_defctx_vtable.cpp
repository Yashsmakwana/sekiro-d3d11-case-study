#include <windows.h>
#include <d3d11.h>
#include <stdio.h>
#include <atomic>
#include <vector>
#include "MinHook/include/MinHook.h"

typedef void (STDMETHODCALLTYPE* PFN_SetSRVs)(ID3D11DeviceContext*, UINT, UINT, void* const*);
static PFN_SetSRVs gOrigImmPS = nullptr;
static PFN_SetSRVs gOrigDefPS = nullptr;
static PFN_SetSRVs gOrigImmCS = nullptr;
static PFN_SetSRVs gOrigDefCS = nullptr;
static std::atomic<int> gImmHits(0);
static std::atomic<int> gDefHits(0);

static inline bool IsValidPtr(void* p)
{
    ULONG_PTR v = (ULONG_PTR)p;
    return v == 0 || (v >= 0x10000ULL && v <= 0x00007FFFFFFFFFFFULL && (v & 7ULL) == 0);
}

static void STDMETHODCALLTYPE hkPS_Imm(ID3D11DeviceContext* c, UINT s, UINT n, void* const* pp)
{
    void* clean[16] = {};
    if (pp && n <= 16)
    {
        for (UINT i = 0; i < n; i++)
            if (!IsValidPtr(pp[i])) { gImmHits.fetch_add(1); for (UINT j = 0; j < n; j++) clean[j] = IsValidPtr(pp[j]) ? pp[j] : nullptr; gOrigImmPS(c, s, n, clean); return; }
    }
    gOrigImmPS(c, s, n, pp);
}

static void STDMETHODCALLTYPE hkPS_Def(ID3D11DeviceContext* c, UINT s, UINT n, void* const* pp)
{
    void* clean[16] = {};
    if (pp && n <= 16)
    {
        for (UINT i = 0; i < n; i++)
            if (!IsValidPtr(pp[i])) { gDefHits.fetch_add(1); for (UINT j = 0; j < n; j++) clean[j] = IsValidPtr(pp[j]) ? pp[j] : nullptr; gOrigDefPS(c, s, n, clean); return; }
    }
    gOrigDefPS(c, s, n, pp);
}

static void STDMETHODCALLTYPE hkCS_Imm(ID3D11DeviceContext* c, UINT s, UINT n, void* const* pp)
{
    void* clean[16] = {};
    if (pp && n <= 16)
    {
        for (UINT i = 0; i < n; i++)
            if (!IsValidPtr(pp[i])) { gImmHits.fetch_add(1); for (UINT j = 0; j < n; j++) clean[j] = IsValidPtr(pp[j]) ? pp[j] : nullptr; gOrigImmCS(c, s, n, clean); return; }
    }
    gOrigImmCS(c, s, n, pp);
}

static void STDMETHODCALLTYPE hkCS_Def(ID3D11DeviceContext* c, UINT s, UINT n, void* const* pp)
{
    void* clean[16] = {};
    if (pp && n <= 16)
    {
        for (UINT i = 0; i < n; i++)
            if (!IsValidPtr(pp[i])) { gDefHits.fetch_add(1); for (UINT j = 0; j < n; j++) clean[j] = IsValidPtr(pp[j]) ? pp[j] : nullptr; gOrigDefCS(c, s, n, clean); return; }
    }
    gOrigDefCS(c, s, n, pp);
}

int main()
{
    if (MH_Initialize() != MH_OK) { printf("FAIL: MH_Initialize\n"); return 1; }
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* imm = nullptr;
    ID3D11DeviceContext* def = nullptr;
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &imm);
    if (FAILED(hr) || !dev || !imm) { printf("FAIL: D3D11CreateDevice hr=0x%08X\n", (unsigned)hr); return 1; }
    hr = dev->CreateDeferredContext(0, &def);
    if (FAILED(hr) || !def) { printf("FAIL: CreateDeferredContext hr=0x%08X\n", (unsigned)hr); return 1; }

    void** immVt = *(void***)imm;
    void** defVt = *(void***)def;
    static const UINT kSlots[18] = { 8, 25, 31, 59, 63, 67, 68, 33, 34, 46, 47, 49, 50, 51, 52, 53, 54, 57 };
    int diff = 0;
    for (UINT s : kSlots)
        if (immVt[s] != defVt[s]) diff++;
    printf("INFO: distinct ImmCtx vs DefCtx slots = %d/18\n", diff);

    int ok = 1;
    ok &= (MH_CreateHook(immVt[8],  (LPVOID)&hkPS_Imm, (LPVOID*)&gOrigImmPS) == MH_OK && MH_EnableHook(immVt[8])  == MH_OK);
    ok &= (MH_CreateHook(defVt[8],  (LPVOID)&hkPS_Def, (LPVOID*)&gOrigDefPS) == MH_OK && MH_EnableHook(defVt[8])  == MH_OK);
    ok &= (MH_CreateHook(immVt[67], (LPVOID)&hkCS_Imm, (LPVOID*)&gOrigImmCS) == MH_OK && MH_EnableHook(immVt[67]) == MH_OK);
    ok &= (MH_CreateHook(defVt[67], (LPVOID)&hkCS_Def, (LPVOID*)&gOrigDefCS) == MH_OK && MH_EnableHook(defVt[67]) == MH_OK);
    if (!ok) { printf("FAIL: MinHook install on Imm/Def vtables\n"); return 1; }

    void* bad[4] = { (void*)0xFFFFFFFFFFFFFFFFULL, nullptr, (void*)0x7f7fffff7f7fffffULL, (void*)0x123ULL };
    def->PSSetShaderResources(0, 4, (ID3D11ShaderResourceView* const*)bad);
    def->CSSetShaderResources(0, 4, (ID3D11ShaderResourceView* const*)bad);
    imm->PSSetShaderResources(0, 4, (ID3D11ShaderResourceView* const*)bad);
    imm->CSSetShaderResources(0, 4, (ID3D11ShaderResourceView* const*)bad);

    bool pass = (diff == 18 && gImmHits.load() == 2 && gDefHits.load() == 2);
    printf("%s: ImmHits=%d DefHits=%d (expected 2/2, zero crash)\n", pass ? "PASS" : "FAIL", gImmHits.load(), gDefHits.load());

    def->Release();
    imm->Release();
    dev->Release();
    MH_Uninitialize();
    return pass ? 0 : 1;
}
