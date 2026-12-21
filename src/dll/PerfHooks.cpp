#include "PerfHooks.h"
#include "DxgiUpscaler.h"
#include "AOBScanner.h"
#include "ModEngineLog.h"
#include "ModLoader.h"
#include "TelemetryCore.h"
#include "MinHook/include/MinHook.h"
#include <d3d11.h>
#include <dxgi1_2.h>
#include <dxgi1_5.h>
#include <mmsystem.h>
#include <psapi.h>
#include <immintrin.h>
#include <math.h>
#include <vector>
#include <algorithm>
#include <mutex>
#include <atomic>
#include <stdio.h>

static bool gForceNoVSyncCliff = false;
static double gTargetFps = 60.0;
static bool gLogTelemetry = true;
static bool gUseFlipModel = true;

static UpscalerConfig gUpscalerCfg;
static DxgiUpscaler gUpscaler;
static std::atomic<UINT> gAtomicRenderW(0);
static std::atomic<UINT> gAtomicRenderH(0);
static std::atomic<bool> gUpscalerActive(false);
static std::atomic<bool> gUpscalerClientHookActive(false);
static thread_local bool gTlsInInternalFsr = false;
struct ScopedInternalFsr
{
	bool prev;
	ScopedInternalFsr() : prev(gTlsInInternalFsr) { gTlsInInternalFsr = true; }
	~ScopedInternalFsr() { gTlsInInternalFsr = prev; }
};
static volatile LONG gCrashOwnerTid = 0;
bool IsCrashInProgress()
{
	return InterlockedCompareExchange(&gCrashOwnerTid, 0, 0) != 0;
}
static std::atomic<bool> gUpscalerConfigDirty(false);
static std::mutex gFsrMutex;
static IDXGISwapChain* gMainSwapChain = nullptr;
static HWND gGameWnd = NULL;
static int gFsrMonL = 0, gFsrMonT = 0;
static UINT gFsrWinW = 0, gFsrWinH = 0;
static std::atomic<bool> gFsrBorderlessReasserted(false);
static bool gPrevHotkeyState[4] = {};
static DWORD gLastHotkeySaveTick = 0;

typedef BOOL(WINAPI* PFN_GetClientRect)(HWND hWnd, LPRECT lpRect);
typedef BOOL(WINAPI* PFN_ScreenToClient)(HWND hWnd, LPPOINT lpPoint);
typedef BOOL(WINAPI* PFN_SetWindowPos)(HWND hWnd, HWND hWndInsertAfter, int X, int Y, int cx, int cy, UINT uFlags);
static PFN_GetClientRect fpOriginalGetClientRect = nullptr;
static PFN_ScreenToClient fpOriginalScreenToClient = nullptr;
static PFN_SetWindowPos fpOriginalSetWindowPos = nullptr;
static std::atomic<bool> gUser32Hooked(false);

typedef HRESULT(STDMETHODCALLTYPE* PFN_GetDesc)(IDXGISwapChain* pSwapChain, DXGI_SWAP_CHAIN_DESC* pDesc);
typedef HRESULT(STDMETHODCALLTYPE* PFN_SetFullscreenState)(IDXGISwapChain* pSwapChain, BOOL Fullscreen, IDXGIOutput* pTarget);
typedef HRESULT(STDMETHODCALLTYPE* PFN_ResizeTarget)(IDXGISwapChain* pSwapChain, const DXGI_MODE_DESC* pNewTargetParameters);
static PFN_SwapGetBuffer fpOriginalGetBuffer = nullptr;
static PFN_GetDesc fpOriginalGetDesc = nullptr;
static PFN_SetFullscreenState fpOriginalSetFullscreenState = nullptr;
static PFN_ResizeTarget fpOriginalResizeTarget = nullptr;

static LARGE_INTEGER gQpcFreq = {};
static LARGE_INTEGER gLastPresentQpc = {};
static LARGE_INTEGER gNextTargetQpc = {};
static bool gTimerPeriodSet = false;
static HANDLE gWaitTimer = NULL;
static std::atomic<bool> gDeviceLatencyConfigured(false);
static std::atomic<bool> gFlipTearingEligible(false);
static std::atomic<bool> gFactoryTearingSupported(false);
static std::atomic<DWORD> gDummyDxgiThreadId(0);
static inline bool IsDummyDxgiThread()
{
	return gDummyDxgiThreadId.load() == GetCurrentThreadId();
}
static std::atomic<bool> gActiveSwapIsFlip(false);
static std::atomic<bool> gActiveSwapHasTearing(false);

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

static const IID AGY_IID_IDXGIFactory = { 0x7b7166ec, 0x21c7, 0x44ae, { 0xb2, 0x1a, 0xc9, 0xae, 0x32, 0x1a, 0xe3, 0x69 } };
static const IID AGY_IID_IDXGIFactory5 = { 0x7632e1f5, 0xee65, 0x4dca, { 0x87, 0xfd, 0x84, 0xcd, 0x75, 0xf8, 0x83, 0x8d } };
static const IID AGY_IID_IDXGISwapChain1 = { 0x790a45f7, 0x0d42, 0x4876, { 0x98, 0x3a, 0x0a, 0x55, 0xcf, 0xe6, 0xf4, 0xaa } };

static std::mutex gStatsMutex;
static TelemetryV2::BoundedRing<TelemetryV2::FrameRecord> gFrameRing(4096);
static TelemetryV2::QpcUtcAnchor gTelemAnchor;
static TelemetryV2::SequenceGenerator gBucketSeq;
static TelemetryV2::SequenceGenerator gFrameSeq;
static std::string gDaemonSessionId;
static std::string gLaunchId;
static bool gDaemonSessionLive = false;
static double gSumWorkMs = 0.0;
static double gSumUpscaleMs = 0.0;
static double gSumWaitMs = 0.0;
static double gSumPresentMs = 0.0;
static double gSumOtherMs = 0.0;
static double gSumHotkeyIoMs = 0.0;
static std::vector<double> gBucketFrameMs;
static std::vector<double> gSortScratch;
static TelemetryV2::RollingTailWindow gSessionTail(18000);
static HANDLE gPerfFile = INVALID_HANDLE_VALUE;
static HANDLE gHitchFile = INVALID_HANDLE_VALUE;
static double gLastFlushQpcS = 0.0;
static int gHitchLoggedCount = 0;
static uint64_t gHitchDroppedCount = 0;

typedef HRESULT (STDMETHODCALLTYPE *PFN_Present)(IDXGISwapChain* pSwapChain, UINT SyncInterval, UINT Flags);
typedef HRESULT (STDMETHODCALLTYPE *PFN_Present1)(IDXGISwapChain1* pSwapChain, UINT SyncInterval, UINT PresentFlags, const DXGI_PRESENT_PARAMETERS* pPresentParameters);
typedef HRESULT (STDMETHODCALLTYPE *PFN_ResizeBuffers)(IDXGISwapChain* pSwapChain, UINT BufferCount, UINT Width, UINT Height, DXGI_FORMAT NewFormat, UINT SwapChainFlags);
typedef HRESULT (STDMETHODCALLTYPE *PFN_CreateSwapChain)(IDXGIFactory* pFactory, IUnknown* pDevice, DXGI_SWAP_CHAIN_DESC* pDesc, IDXGISwapChain** ppSwapChain);
typedef HRESULT (STDMETHODCALLTYPE *PFN_CreateSwapChainForHwnd)(IDXGIFactory2* pFactory, IUnknown* pDevice, HWND hWnd, const DXGI_SWAP_CHAIN_DESC1* pDesc, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* pFsDesc, IDXGIOutput* pOutput, IDXGISwapChain1** ppSwapChain);
typedef HRESULT (WINAPI *PFN_CreateDXGIFactory)(REFIID riid, void** ppFactory);
typedef HRESULT (WINAPI *PFN_D3D11CreateDeviceAndSwapChain)(
	IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT,
	const D3D_FEATURE_LEVEL*, UINT, UINT, const DXGI_SWAP_CHAIN_DESC*,
	IDXGISwapChain**, ID3D11Device**, D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);

static PFN_Present fpOriginalPresent = nullptr;
static PFN_Present1 fpOriginalPresent1 = nullptr;
static PFN_ResizeBuffers fpOriginalResizeBuffers = nullptr;
static PFN_CreateSwapChain fpOriginalCreateSwapChain = nullptr;
static PFN_CreateSwapChainForHwnd fpOriginalCreateSwapChainForHwnd = nullptr;
static PFN_CreateDXGIFactory fpOriginalCreateDXGIFactory = nullptr;
static PFN_CreateDXGIFactory fpOriginalCreateDXGIFactory1 = nullptr;
static PFN_D3D11CreateDeviceAndSwapChain fpOriginalD3D11CreateDeviceAndSwapChain = nullptr;
static std::atomic<bool> gPresentHooked(false);
static std::mutex gDxgiHookMutex;
static std::vector<void*> gHookedSwapCreators;

static bool TryHookUnique(void* addr, LPVOID hookFn, LPVOID* origFn, const wchar_t* label)
{
	if (!addr) return false;
	std::lock_guard<std::mutex> lk(gDxgiHookMutex);
	for (void* p : gHookedSwapCreators)
		if (p == addr) return false;
	MH_STATUS st = MH_CreateHook(addr, hookFn, origFn);
	if (st == MH_OK && MH_EnableHook(addr) == MH_OK)
	{
		gHookedSwapCreators.push_back(addr);
		MELog(L"[DXGI] Hooked %ls at %p", label, addr);
		return true;
	}
	return false;
}

static BOOL WINAPI hkGetClientRect(HWND hWnd, LPRECT lpRect)
{
	UINT rw = gAtomicRenderW.load(std::memory_order_acquire);
	UINT rh = gAtomicRenderH.load(std::memory_order_acquire);
	if (gUpscalerClientHookActive.load(std::memory_order_acquire) && hWnd && hWnd == gGameWnd && lpRect && rw > 0 && rh > 0)
	{
		lpRect->left = 0;
		lpRect->top = 0;
		lpRect->right = (LONG)rw;
		lpRect->bottom = (LONG)rh;
		return TRUE;
	}
	return fpOriginalGetClientRect(hWnd, lpRect);
}

static BOOL WINAPI hkScreenToClient(HWND hWnd, LPPOINT lpPoint)
{
	BOOL ok = fpOriginalScreenToClient(hWnd, lpPoint);
	UINT rw = gAtomicRenderW.load(std::memory_order_acquire);
	UINT rh = gAtomicRenderH.load(std::memory_order_acquire);
	if (ok && gUpscalerClientHookActive.load(std::memory_order_acquire) && hWnd && hWnd == gGameWnd && lpPoint && rw > 0 && rh > 0 && gFsrWinW > 0 && gFsrWinH > 0)
	{
		lpPoint->x = (LONG)llround((double)lpPoint->x * (double)rw / (double)gFsrWinW);
		lpPoint->y = (LONG)llround((double)lpPoint->y * (double)rh / (double)gFsrWinH);
	}
	return ok;
}

static void EnsureGameBorderlessStyle(HWND hWnd)
{
	LONG_PTR style = GetWindowLongPtrW(hWnd, GWL_STYLE);
	if ((style & WS_CAPTION) || (style & WS_THICKFRAME) || !(style & WS_POPUP))
	{
		style &= ~(WS_CAPTION | WS_THICKFRAME | WS_MINIMIZEBOX | WS_MAXIMIZEBOX | WS_SYSMENU);
		style |= (WS_POPUP | WS_VISIBLE);
		SetWindowLongPtrW(hWnd, GWL_STYLE, style);
	}
}

static BOOL WINAPI hkSetWindowPos(HWND hWnd, HWND hWndInsertAfter, int X, int Y, int cx, int cy, UINT uFlags)
{
	if (gUpscalerClientHookActive.load(std::memory_order_acquire) && hWnd && hWnd == gGameWnd && gFsrWinW > 0 && gFsrWinH > 0)
	{
		if (!(uFlags & SWP_NOSIZE) && (cx != (int)gFsrWinW || cy != (int)gFsrWinH))
		{
			EnsureGameBorderlessStyle(hWnd);
			X = gFsrMonL;
			Y = gFsrMonT;
			cx = (int)gFsrWinW;
			cy = (int)gFsrWinH;
			uFlags = (uFlags & ~SWP_NOMOVE) | SWP_FRAMECHANGED;
		}
	}
	return fpOriginalSetWindowPos(hWnd, hWndInsertAfter, X, Y, cx, cy, uFlags);
}

static void HookUser32ForFsr()
{
	if (gUser32Hooked.exchange(true)) return;
	HMODULE hU32 = GetModuleHandleW(L"user32.dll");
	if (!hU32) return;
	void* pGcr = (void*)GetProcAddress(hU32, "GetClientRect");
	void* pStc = (void*)GetProcAddress(hU32, "ScreenToClient");
	void* pSwp = (void*)GetProcAddress(hU32, "SetWindowPos");
	TryHookUnique(pGcr, (LPVOID)&hkGetClientRect, (LPVOID*)&fpOriginalGetClientRect, L"User32::GetClientRect");
	TryHookUnique(pStc, (LPVOID)&hkScreenToClient, (LPVOID*)&fpOriginalScreenToClient, L"User32::ScreenToClient");
	TryHookUnique(pSwp, (LPVOID)&hkSetWindowPos, (LPVOID*)&fpOriginalSetWindowPos, L"User32::SetWindowPos");
}

struct FsrTargetGeom
{
	bool active = false;
	HWND hWnd = NULL;
	UINT reqW = 0, reqH = 0;
	int monL = 0, monT = 0;
	UINT winW = 0, winH = 0;
	UINT physW = 0, physH = 0;
};

static bool PrepareFsrSwapChainGeom(HWND hWnd, UINT reqW, UINT reqH, UINT sampleCount, FsrTargetGeom& g)
{
	if (gUpscalerCfg.mode == UpscaleMode::Off || !hWnd || reqW <= 16 || reqH <= 16 || sampleCount != 1)
		return false;
	HMONITOR hMon = MonitorFromWindow(hWnd, MONITOR_DEFAULTTONEAREST);
	MONITORINFOEXW mi = {};
	mi.cbSize = sizeof(mi);
	if (!GetMonitorInfoW(hMon, &mi))
		return false;
	int monL = mi.rcMonitor.left;
	int monT = mi.rcMonitor.top;
	UINT winW = (UINT)(mi.rcMonitor.right - mi.rcMonitor.left);
	UINT winH = (UINT)(mi.rcMonitor.bottom - mi.rcMonitor.top);
	UINT physW = winW, physH = winH;
	DEVMODEW dm = {};
	dm.dmSize = sizeof(dm);
	if (EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm) && dm.dmPelsWidth > 0 && dm.dmPelsHeight > 0)
	{
		physW = dm.dmPelsWidth;
		physH = dm.dmPelsHeight;
	}
	if (physW <= reqW || physH <= reqH)
		return false;

	g.active = true;
	g.hWnd = hWnd;
	g.reqW = reqW;
	g.reqH = reqH;
	g.monL = monL;
	g.monT = monT;
	g.winW = winW;
	g.winH = winH;
	g.physW = physW;
	g.physH = physH;

	gGameWnd = hWnd;
	gAtomicRenderW.store(reqW, std::memory_order_release);
	gAtomicRenderH.store(reqH, std::memory_order_release);
	gFsrMonL = monL;
	gFsrMonT = monT;
	gFsrWinW = winW;
	gFsrWinH = winH;
	gFsrBorderlessReasserted.store(false);
	HookUser32ForFsr();
	gUpscalerClientHookActive.store(true, std::memory_order_release);

	EnsureGameBorderlessStyle(hWnd);
	if (fpOriginalSetWindowPos)
		fpOriginalSetWindowPos(hWnd, HWND_TOP, monL, monT, (int)winW, (int)winH, SWP_FRAMECHANGED | SWP_SHOWWINDOW);
	else
		SetWindowPos(hWnd, HWND_TOP, monL, monT, (int)winW, (int)winH, SWP_FRAMECHANGED | SWP_SHOWWINDOW);
	MELog(L"[Upscaler] Borderless %ux%u -> win(%dx%u at %d,%d) phys(%ux%u)",
		reqW, reqH, (int)winW, winH, monL, monT, physW, physH);
	return true;
}

static HRESULT STDMETHODCALLTYPE hkGetBuffer(IDXGISwapChain* pSwapChain, UINT Buffer, REFIID riid, void** ppSurface);
static HRESULT STDMETHODCALLTYPE hkGetDesc(IDXGISwapChain* pSwapChain, DXGI_SWAP_CHAIN_DESC* pDesc);
static HRESULT STDMETHODCALLTYPE hkSetFullscreenState(IDXGISwapChain* pSwapChain, BOOL Fullscreen, IDXGIOutput* pTarget);
static HRESULT STDMETHODCALLTYPE hkResizeTarget(IDXGISwapChain* pSwapChain, const DXGI_MODE_DESC* pNewTargetParameters);
static HRESULT STDMETHODCALLTYPE hkPresent(IDXGISwapChain* pSwapChain, UINT SyncInterval, UINT Flags);
static HRESULT STDMETHODCALLTYPE hkPresent1(IDXGISwapChain1* pSwapChain, UINT SyncInterval, UINT PresentFlags, const DXGI_PRESENT_PARAMETERS* pPresentParameters);
static HRESULT STDMETHODCALLTYPE hkResizeBuffers(IDXGISwapChain* pSwapChain, UINT BufferCount, UINT Width, UINT Height, DXGI_FORMAT NewFormat, UINT SwapChainFlags);

static void HookD3D11ContextViewSetters(IUnknown* pDevUnk);

static void HookSwapChainPresentVtbl(IDXGISwapChain* sc)
{
	if (!sc) return;
	void** vt = *(void***)sc;
	if (TryHookUnique(vt[8], (LPVOID)&hkPresent, (LPVOID*)&fpOriginalPresent, L"SwapChain::Present"))
		gPresentHooked.store(true);

	IDXGISwapChain1* sc1 = nullptr;
	if (SUCCEEDED(sc->QueryInterface(AGY_IID_IDXGISwapChain1, (void**)&sc1)) && sc1)
	{
		void** vt1 = *(void***)sc1;
		TryHookUnique(vt1[22], (LPVOID)&hkPresent1, (LPVOID*)&fpOriginalPresent1, L"IDXGISwapChain1::Present1");
		sc1->Release();
	}
}

static void FinalizeFsrSwapChain(IDXGISwapChain* sc, IUnknown* pDev, const FsrTargetGeom& g, DXGI_FORMAT fmt)
{
	if (!sc || !pDev || !g.active) return;
	void** vt = *(void***)sc;
	HookSwapChainPresentVtbl(sc);
	TryHookUnique(vt[9], (LPVOID)&hkGetBuffer, (LPVOID*)&fpOriginalGetBuffer, L"SwapChain::GetBuffer");
	TryHookUnique(vt[10], (LPVOID)&hkSetFullscreenState, (LPVOID*)&fpOriginalSetFullscreenState, L"SwapChain::SetFullscreenState");
	TryHookUnique(vt[12], (LPVOID)&hkGetDesc, (LPVOID*)&fpOriginalGetDesc, L"SwapChain::GetDesc");
	TryHookUnique(vt[13], (LPVOID)&hkResizeBuffers, (LPVOID*)&fpOriginalResizeBuffers, L"SwapChain::ResizeBuffers");
	TryHookUnique(vt[14], (LPVOID)&hkResizeTarget, (LPVOID*)&fpOriginalResizeTarget, L"SwapChain::ResizeTarget");
	HookD3D11ContextViewSetters(pDev);

	std::lock_guard<std::mutex> lk(gFsrMutex);
	gUpscaler.cfg = gUpscalerCfg;
	bool ok = false;
	{
		ScopedInternalFsr _fsrScope;
		ok = gUpscaler.EnsureDeviceAndShaders(pDev) &&
			gUpscaler.EnsureSizeResources(g.reqW, g.reqH, g.physW, g.physH, fmt, sc, fpOriginalGetBuffer);
	}
	if (ok)
	{
		gMainSwapChain = sc;
		gAtomicRenderW.store(gUpscaler.renderW, std::memory_order_release);
		gAtomicRenderH.store(gUpscaler.renderH, std::memory_order_release);
		gUpscalerActive.store(true, std::memory_order_release);
		MELog(L"[Upscaler] Pipeline v2 active on SwapChain %p (%ux%u -> %ux%u)", sc, g.reqW, g.reqH, g.physW, g.physH);
	}
	else
	{
		gUpscalerActive.store(false, std::memory_order_release);
		gUpscalerClientHookActive.store(false, std::memory_order_release);
		MELog(L"[Upscaler] Init failed cleanly; falling back to native SwapChain.");
	}
}

void ConfigureUpscaler(const UpscalerConfig& cfg)
{
	gUpscalerCfg = cfg;
	MELog(L"[Upscaler] Config: mode=%ls aspect=%ls target=%ux%u sharp=%d%% edgeAA=%d dither=%d cache=%d hotkeys=%d",
		UpscaleModeName(cfg.mode), AspectModeName(cfg.aspectMode),
		cfg.renderW, cfg.renderH, cfg.sharpnessPct, cfg.edgeAA,
		(int)cfg.dither, (int)cfg.shaderCache, (int)cfg.hotkeys);
}

void ApplyCustomWindowedResPatch()
{
	if (gUpscalerCfg.mode == UpscaleMode::Off || gUpscalerCfg.renderW < 320 || gUpscalerCfg.renderH < 200) return;
	HMODULE hExe = GetModuleHandleW(NULL);
	if (!hExe) return;
	const BYTE* base = (const BYTE*)hExe;
	const auto* dos = (const IMAGE_DOS_HEADER*)base;
	if (dos->e_magic != IMAGE_DOS_SIGNATURE) return;
	const auto* nt = (const IMAGE_NT_HEADERS*)(base + dos->e_lfanew);
	if (nt->Signature != IMAGE_NT_SIGNATURE) return;

	static const UINT32 kSig[12] = { 800, 450, 1024, 576, 1152, 648, 1280, 720, 1440, 810, 1600, 900 };
	const IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
	for (WORD i = 0; i < nt->FileHeader.NumberOfSections; i++, sec++)
	{
		if ((sec->Characteristics & IMAGE_SCN_MEM_WRITE) == 0 || (sec->Characteristics & IMAGE_SCN_MEM_DISCARDABLE) != 0)
			continue;
		DWORD sz = sec->Misc.VirtualSize ? sec->Misc.VirtualSize : sec->SizeOfRawData;
		if (sz < sizeof(kSig)) continue;
		BYTE* start = (BYTE*)(base + sec->VirtualAddress);
		for (DWORD off = 0; off + sizeof(kSig) <= sz; off += 4)
		{
			if (memcmp(start + off, kSig, sizeof(kSig)) == 0)
			{
				UINT32* entry1 = (UINT32*)(start + off + 8);
				DWORD oldProt = 0;
				if (VirtualProtect(entry1, 8, PAGE_READWRITE, &oldProt))
				{
					entry1[0] = gUpscalerCfg.renderW;
					entry1[1] = gUpscalerCfg.renderH;
					VirtualProtect(entry1, 8, oldProt, &oldProt);
					MELog(L"[Upscaler] Patched Sekiro windowed resolution table[1] (1024x576 -> %ux%u) at %p",
						gUpscalerCfg.renderW, gUpscalerCfg.renderH, entry1);
					return;
				}
			}
		}
	}
	MELog(L"[Upscaler] Windowed resolution table signature not found (skipping safely).");
}

typedef void(__fastcall *PFN_SetStageViews)(void* pCtx, void* p2, UINT startSlot, UINT numViews, void** ppViews);
static constexpr int MAX_VIEW_SETTERS = 20;
static PFN_SetStageViews gOrigViewSetters[MAX_VIEW_SETTERS] = {};
static std::atomic<int> gSanitizedCount(0);
static std::atomic<int> gVehRecoveredCount(0);
static std::atomic<int> gD3D11VehCount(0);
static PVOID gVehHandle = nullptr;
static ULONG_PTR gD3D11Base = 0;
static ULONG_PTR gD3D11End = 0;

static inline bool IsValidUserViewPtr(void* p)
{
	ULONG_PTR v = (ULONG_PTR)p;
	return v == 0 || (v >= 0x10000ULL && v <= 0x00007FFFFFFFFFFFULL && (v & 7ULL) == 0);
}

static inline bool SanitizeViewArray(void* const* ppViews, UINT count, void** cleanBuf, ULONG_PTR& badOut, void* const*& outPtr)
{
	outPtr = ppViews;
	badOut = 0;
	if (!ppViews || count == 0 || count > 128) return false;
	if ((ULONG_PTR)ppViews < 0x10000ULL || (ULONG_PTR)ppViews > 0x00007FFFFFFFFFFFULL) return false;
	for (UINT i = 0; i < count; i++)
	{
		if (!IsValidUserViewPtr(ppViews[i]))
		{
			badOut = (ULONG_PTR)ppViews[i];
			for (UINT j = 0; j < count; j++)
				cleanBuf[j] = IsValidUserViewPtr(ppViews[j]) ? ppViews[j] : nullptr;
			outPtr = cleanBuf;
			return true;
		}
	}
	return false;
}

static void SanitizeAndCallViewSetter(int idx, void* pCtx, void* p2, UINT startSlot, UINT numViews, void** ppViews)
{
	PFN_SetStageViews orig = gOrigViewSetters[idx];
	if (!orig) return;

	void* cleanViews[128];
	ULONG_PTR badSample = 0;
	void* const* usePtr = ppViews;
	if (SanitizeViewArray(ppViews, numViews, cleanViews, badSample, usePtr))
	{
		int hit = gSanitizedCount.fetch_add(1) + 1;
		if (hit <= 10)
		{
			MELog(L"[CrashFix] Sanitized invalid CGView ptr=0x%llX in D3D11 setter[%d] (slot=%u, n=%u, hit#%d)",
				(unsigned long long)badSample, idx, startSlot, numViews, hit);
		}
		orig(pCtx, p2, startSlot, numViews, (void**)usePtr);
		return;
	}
	orig(pCtx, p2, startSlot, numViews, ppViews);
}

typedef void (STDMETHODCALLTYPE* PFN_CtxSetSRVs)(ID3D11DeviceContext* ctx, UINT StartSlot, UINT NumViews, void* const* ppSRVs);
typedef void (STDMETHODCALLTYPE* PFN_CtxCSSetUAVs)(ID3D11DeviceContext* ctx, UINT StartSlot, UINT NumUAVs, void* const* ppUAVs, const UINT* pInitialCounts);
typedef void (STDMETHODCALLTYPE* PFN_CtxOMSetRTVs)(ID3D11DeviceContext* ctx, UINT NumViews, void* const* ppRTVs, void* pDSV);
typedef void (STDMETHODCALLTYPE* PFN_CtxOMSetRTVsAndUAVs)(ID3D11DeviceContext* ctx, UINT NumRTVs, void* const* ppRTVs, void* pDSV, UINT UAVStartSlot, UINT NumUAVs, void* const* ppUAVs, const UINT* pInitialCounts);
typedef void (STDMETHODCALLTYPE* PFN_CtxClearRTV)(ID3D11DeviceContext* ctx, void* pRTV, const FLOAT ColorRGBA[4]);
typedef void (STDMETHODCALLTYPE* PFN_CtxClearUAVUint)(ID3D11DeviceContext* ctx, void* pUAV, const UINT Values[4]);
typedef void (STDMETHODCALLTYPE* PFN_CtxClearUAVFloat)(ID3D11DeviceContext* ctx, void* pUAV, const FLOAT Values[4]);
typedef void (STDMETHODCALLTYPE* PFN_CtxClearDSV)(ID3D11DeviceContext* ctx, void* pDSV, UINT ClearFlags, FLOAT Depth, UINT8 Stencil);
typedef void (STDMETHODCALLTYPE* PFN_CtxGenerateMips)(ID3D11DeviceContext* ctx, void* pSRV);
typedef void (STDMETHODCALLTYPE* PFN_CtxCopyResource)(ID3D11DeviceContext* ctx, void* pDst, void* pSrc);
typedef void (STDMETHODCALLTYPE* PFN_CtxCopySubresourceRegion)(ID3D11DeviceContext* ctx, void* pDst, UINT DstSub, UINT X, UINT Y, UINT Z, void* pSrc, UINT SrcSub, const void* pBox);
typedef void (STDMETHODCALLTYPE* PFN_CtxCopyStructureCount)(ID3D11DeviceContext* ctx, void* pDstBuf, UINT DstOff, void* pSrcUAV);
typedef void (STDMETHODCALLTYPE* PFN_CtxResolveSubresource)(ID3D11DeviceContext* ctx, void* pDst, UINT DstSub, void* pSrc, UINT SrcSub, DXGI_FORMAT Fmt);

static PFN_CtxSetSRVs gOrigCtxSetSRVs[2][6] = {};
static PFN_CtxCSSetUAVs gOrigCtxCSSetUAVs[2] = {};
static PFN_CtxOMSetRTVs gOrigCtxOMSetRTVs[2] = {};
static PFN_CtxOMSetRTVsAndUAVs gOrigCtxOMSetRTVsAndUAVs[2] = {};
static PFN_CtxClearRTV gOrigCtxClearRTV[2] = {};
static PFN_CtxClearUAVUint gOrigCtxClearUAVUint[2] = {};
static PFN_CtxClearUAVFloat gOrigCtxClearUAVFloat[2] = {};
static PFN_CtxClearDSV gOrigCtxClearDSV[2] = {};
static PFN_CtxGenerateMips gOrigCtxGenerateMips[2] = {};
static PFN_CtxCopyResource gOrigCtxCopyResource[2] = {};
static PFN_CtxCopySubresourceRegion gOrigCtxCopySubresourceRegion[2] = {};
static PFN_CtxCopyStructureCount gOrigCtxCopyStructureCount[2] = {};
static PFN_CtxResolveSubresource gOrigCtxResolveSubresource[2] = {};
static std::atomic<int> gCtxSanitizedCount(0);
static std::atomic<int> gImmCtxHooksInstalled(0);
static std::atomic<int> gDefCtxHooksInstalled(0);

static inline const wchar_t* CtxKindLabel(int k) { return (k == 0) ? L"Imm" : L"Def"; }

static inline bool CheckValidCtxPtrs(int ctxKind, const wchar_t* method, void* p1, void* p2 = nullptr)
{
	if (IsValidUserViewPtr(p1) && IsValidUserViewPtr(p2))
		return true;
	int hit = gCtxSanitizedCount.fetch_add(1) + 1;
	if (hit <= 25)
	{
		MELog(L"[CrashFix] Blocked invalid pointer in Context[%ls]::%ls (p1=%p p2=%p hit#%d)",
			CtxKindLabel(ctxKind), method, p1, p2, hit);
	}
	return false;
}

template<int K>
static void STDMETHODCALLTYPE hkCtxClearRenderTargetView(ID3D11DeviceContext* ctx, void* pRTV, const FLOAT ColorRGBA[4])
{
	if (!gOrigCtxClearRTV[K]) return;
	if (!gTlsInInternalFsr && (!pRTV || !CheckValidCtxPtrs(K, L"ClearRenderTargetView", pRTV)))
	{
		if (pRTV) return;
	}
	gOrigCtxClearRTV[K](ctx, pRTV, ColorRGBA);
}
template<int K>
static void STDMETHODCALLTYPE hkCtxClearUnorderedAccessViewUint(ID3D11DeviceContext* ctx, void* pUAV, const UINT Values[4])
{
	if (!gOrigCtxClearUAVUint[K]) return;
	if (!gTlsInInternalFsr && (!pUAV || !CheckValidCtxPtrs(K, L"ClearUnorderedAccessViewUint", pUAV)))
	{
		if (pUAV) return;
	}
	gOrigCtxClearUAVUint[K](ctx, pUAV, Values);
}
template<int K>
static void STDMETHODCALLTYPE hkCtxClearUnorderedAccessViewFloat(ID3D11DeviceContext* ctx, void* pUAV, const FLOAT Values[4])
{
	if (!gOrigCtxClearUAVFloat[K]) return;
	if (!gTlsInInternalFsr && (!pUAV || !CheckValidCtxPtrs(K, L"ClearUnorderedAccessViewFloat", pUAV)))
	{
		if (pUAV) return;
	}
	gOrigCtxClearUAVFloat[K](ctx, pUAV, Values);
}
template<int K>
static void STDMETHODCALLTYPE hkCtxClearDepthStencilView(ID3D11DeviceContext* ctx, void* pDSV, UINT ClearFlags, FLOAT Depth, UINT8 Stencil)
{
	if (!gOrigCtxClearDSV[K]) return;
	if (!gTlsInInternalFsr && (!pDSV || !CheckValidCtxPtrs(K, L"ClearDepthStencilView", pDSV)))
	{
		if (pDSV) return;
	}
	gOrigCtxClearDSV[K](ctx, pDSV, ClearFlags, Depth, Stencil);
}
template<int K>
static void STDMETHODCALLTYPE hkCtxGenerateMips(ID3D11DeviceContext* ctx, void* pSRV)
{
	if (!gOrigCtxGenerateMips[K]) return;
	if (!gTlsInInternalFsr && !CheckValidCtxPtrs(K, L"GenerateMips", pSRV)) return;
	gOrigCtxGenerateMips[K](ctx, pSRV);
}
template<int K>
static void STDMETHODCALLTYPE hkCtxCopyResource(ID3D11DeviceContext* ctx, void* pDst, void* pSrc)
{
	if (!gOrigCtxCopyResource[K]) return;
	if (!gTlsInInternalFsr && !CheckValidCtxPtrs(K, L"CopyResource", pDst, pSrc)) return;
	gOrigCtxCopyResource[K](ctx, pDst, pSrc);
}
template<int K>
static void STDMETHODCALLTYPE hkCtxCopySubresourceRegion(ID3D11DeviceContext* ctx, void* pDst, UINT DstSub, UINT X, UINT Y, UINT Z, void* pSrc, UINT SrcSub, const void* pBox)
{
	if (!gOrigCtxCopySubresourceRegion[K]) return;
	if (!gTlsInInternalFsr && !CheckValidCtxPtrs(K, L"CopySubresourceRegion", pDst, pSrc)) return;
	gOrigCtxCopySubresourceRegion[K](ctx, pDst, DstSub, X, Y, Z, pSrc, SrcSub, pBox);
}
template<int K>
static void STDMETHODCALLTYPE hkCtxCopyStructureCount(ID3D11DeviceContext* ctx, void* pDstBuf, UINT DstOff, void* pSrcUAV)
{
	if (!gOrigCtxCopyStructureCount[K]) return;
	if (!gTlsInInternalFsr && !CheckValidCtxPtrs(K, L"CopyStructureCount", pDstBuf, pSrcUAV)) return;
	gOrigCtxCopyStructureCount[K](ctx, pDstBuf, DstOff, pSrcUAV);
}
template<int K>
static void STDMETHODCALLTYPE hkCtxResolveSubresource(ID3D11DeviceContext* ctx, void* pDst, UINT DstSub, void* pSrc, UINT SrcSub, DXGI_FORMAT Fmt)
{
	if (!gOrigCtxResolveSubresource[K]) return;
	if (!gTlsInInternalFsr && !CheckValidCtxPtrs(K, L"ResolveSubresource", pDst, pSrc)) return;
	gOrigCtxResolveSubresource[K](ctx, pDst, DstSub, pSrc, SrcSub, Fmt);
}

template<int K, int StageIdx>
static void STDMETHODCALLTYPE hkCtxSetShaderResources(ID3D11DeviceContext* ctx, UINT StartSlot, UINT NumViews, void* const* ppSRVs)
{
	PFN_CtxSetSRVs orig = gOrigCtxSetSRVs[K][StageIdx];
	if (!orig) return;
	if (!gTlsInInternalFsr)
	{
		void* clean[128];
		ULONG_PTR bad = 0;
		void* const* usePtr = ppSRVs;
		if (SanitizeViewArray(ppSRVs, NumViews, clean, bad, usePtr))
		{
			int hit = gCtxSanitizedCount.fetch_add(1) + 1;
			if (hit <= 20)
				MELog(L"[CrashFix] Sanitized invalid SRV ptr=0x%llX in Context[%ls] stage=%d (slot=%u, n=%u, hit#%d)", (unsigned long long)bad, CtxKindLabel(K), StageIdx, StartSlot, NumViews, hit);
			orig(ctx, StartSlot, NumViews, usePtr);
			return;
		}
	}
	orig(ctx, StartSlot, NumViews, ppSRVs);
}

template<int K>
static void STDMETHODCALLTYPE hkCtxCSSetUnorderedAccessViews(ID3D11DeviceContext* ctx, UINT StartSlot, UINT NumUAVs, void* const* ppUAVs, const UINT* pInitialCounts)
{
	if (!gOrigCtxCSSetUAVs[K]) return;
	if (!gTlsInInternalFsr)
	{
		void* clean[128];
		ULONG_PTR bad = 0;
		void* const* usePtr = ppUAVs;
		if (SanitizeViewArray(ppUAVs, NumUAVs, clean, bad, usePtr))
		{
			int hit = gCtxSanitizedCount.fetch_add(1) + 1;
			if (hit <= 20)
				MELog(L"[CrashFix] Sanitized invalid UAV ptr=0x%llX in Context[%ls]::CSSetUAVs (slot=%u, n=%u, hit#%d)", (unsigned long long)bad, CtxKindLabel(K), StartSlot, NumUAVs, hit);
			gOrigCtxCSSetUAVs[K](ctx, StartSlot, NumUAVs, usePtr, pInitialCounts);
			return;
		}
	}
	gOrigCtxCSSetUAVs[K](ctx, StartSlot, NumUAVs, ppUAVs, pInitialCounts);
}

template<int K>
static void STDMETHODCALLTYPE hkCtxOMSetRenderTargets(ID3D11DeviceContext* ctx, UINT NumViews, void* const* ppRTVs, void* pDSV)
{
	if (!gOrigCtxOMSetRTVs[K]) return;
	if (!gTlsInInternalFsr)
	{
		void* clean[128];
		ULONG_PTR bad = 0;
		void* const* useRtvs = ppRTVs;
		bool rtvDirty = (NumViews <= 8) && SanitizeViewArray(ppRTVs, NumViews, clean, bad, useRtvs);
		bool dsvDirty = !IsValidUserViewPtr(pDSV);
		if (rtvDirty || dsvDirty)
		{
			int hit = gCtxSanitizedCount.fetch_add(1) + 1;
			if (hit <= 20)
				MELog(L"[CrashFix] Sanitized invalid RTV/DSV (rtv=0x%llX dsv=0x%llX) in Context[%ls]::OMSetRenderTargets (hit#%d)", (unsigned long long)bad, (unsigned long long)(dsvDirty ? (ULONG_PTR)pDSV : 0ULL), CtxKindLabel(K), hit);
			gOrigCtxOMSetRTVs[K](ctx, NumViews, useRtvs, dsvDirty ? nullptr : pDSV);
			return;
		}
	}
	gOrigCtxOMSetRTVs[K](ctx, NumViews, ppRTVs, pDSV);
}

template<int K>
static void STDMETHODCALLTYPE hkCtxOMSetRenderTargetsAndUAVs(ID3D11DeviceContext* ctx, UINT NumRTVs, void* const* ppRTVs, void* pDSV, UINT UAVStartSlot, UINT NumUAVs, void* const* ppUAVs, const UINT* pInitialCounts)
{
	if (!gOrigCtxOMSetRTVsAndUAVs[K]) return;
	if (!gTlsInInternalFsr)
	{
		void* cleanRtv[128];
		void* cleanUav[128];
		ULONG_PTR badRtv = 0, badUav = 0;
		void* const* useRtvs = ppRTVs;
		void* const* useUavs = ppUAVs;
		bool rtvDirty = (NumRTVs <= 8) && SanitizeViewArray(ppRTVs, NumRTVs, cleanRtv, badRtv, useRtvs);
		bool uavDirty = (NumUAVs <= 64) && SanitizeViewArray(ppUAVs, NumUAVs, cleanUav, badUav, useUavs);
		bool dsvDirty = !IsValidUserViewPtr(pDSV);
		if (rtvDirty || uavDirty || dsvDirty)
		{
			int hit = gCtxSanitizedCount.fetch_add(1) + 1;
			if (hit <= 20)
				MELog(L"[CrashFix] Sanitized invalid view in Context[%ls]::OMSetRTVsAndUAVs (hit#%d)", CtxKindLabel(K), hit);
			gOrigCtxOMSetRTVsAndUAVs[K](ctx, NumRTVs, useRtvs, dsvDirty ? nullptr : pDSV, UAVStartSlot, NumUAVs, useUavs, pInitialCounts);
			return;
		}
	}
	gOrigCtxOMSetRTVsAndUAVs[K](ctx, NumRTVs, ppRTVs, pDSV, UAVStartSlot, NumUAVs, ppUAVs, pInitialCounts);
}

template<int K>
static int HookOneContextVtable(ID3D11DeviceContext* pCtx)
{
	if (!pCtx) return 0;
	void** vt = *(void***)pCtx;
	const wchar_t* tag = CtxKindLabel(K);
	int count = 0;
	auto hk = [&](void* target, LPVOID hookFn, LPVOID* origFn, const wchar_t* suffix) {
		wchar_t lbl[96];
		_snwprintf(lbl, 95, L"Context[%ls]::%ls", tag, suffix);
		lbl[95] = L'\0';
		if (TryHookUnique(target, hookFn, origFn, lbl)) count++;
	};
	static const UINT kSrvSlots[6] = { 8, 25, 31, 59, 63, 67 };
	void* srvHooks[6] = {
		(void*)&hkCtxSetShaderResources<K, 0>, (void*)&hkCtxSetShaderResources<K, 1>,
		(void*)&hkCtxSetShaderResources<K, 2>, (void*)&hkCtxSetShaderResources<K, 3>,
		(void*)&hkCtxSetShaderResources<K, 4>, (void*)&hkCtxSetShaderResources<K, 5>
	};
	for (int i = 0; i < 6; i++)
		hk(vt[kSrvSlots[i]], srvHooks[i], (LPVOID*)&gOrigCtxSetSRVs[K][i], L"*SetShaderResources");
	hk(vt[68], (LPVOID)&hkCtxCSSetUnorderedAccessViews<K>, (LPVOID*)&gOrigCtxCSSetUAVs[K], L"CSSetUAVs");
	hk(vt[33], (LPVOID)&hkCtxOMSetRenderTargets<K>, (LPVOID*)&gOrigCtxOMSetRTVs[K], L"OMSetRTVs");
	hk(vt[34], (LPVOID)&hkCtxOMSetRenderTargetsAndUAVs<K>, (LPVOID*)&gOrigCtxOMSetRTVsAndUAVs[K], L"OMSetRTVsAndUAVs");
	hk(vt[46], (LPVOID)&hkCtxCopySubresourceRegion<K>, (LPVOID*)&gOrigCtxCopySubresourceRegion[K], L"CopySubresourceRegion");
	hk(vt[47], (LPVOID)&hkCtxCopyResource<K>, (LPVOID*)&gOrigCtxCopyResource[K], L"CopyResource");
	hk(vt[49], (LPVOID)&hkCtxCopyStructureCount<K>, (LPVOID*)&gOrigCtxCopyStructureCount[K], L"CopyStructureCount");
	hk(vt[50], (LPVOID)&hkCtxClearRenderTargetView<K>, (LPVOID*)&gOrigCtxClearRTV[K], L"ClearRenderTargetView");
	hk(vt[51], (LPVOID)&hkCtxClearUnorderedAccessViewUint<K>, (LPVOID*)&gOrigCtxClearUAVUint[K], L"ClearUAVUint");
	hk(vt[52], (LPVOID)&hkCtxClearUnorderedAccessViewFloat<K>, (LPVOID*)&gOrigCtxClearUAVFloat[K], L"ClearUAVFloat");
	hk(vt[53], (LPVOID)&hkCtxClearDepthStencilView<K>, (LPVOID*)&gOrigCtxClearDSV[K], L"ClearDepthStencilView");
	hk(vt[54], (LPVOID)&hkCtxGenerateMips<K>, (LPVOID*)&gOrigCtxGenerateMips[K], L"GenerateMips");
	hk(vt[57], (LPVOID)&hkCtxResolveSubresource<K>, (LPVOID*)&gOrigCtxResolveSubresource[K], L"ResolveSubresource");
	return count;
}

static void HookD3D11ContextViewSetters(IUnknown* pDevUnk)
{
	if (!pDevUnk) return;
	if (gImmCtxHooksInstalled.load() && gDefCtxHooksInstalled.load()) return;

	ID3D11Device* pDev = nullptr;
	if (FAILED(pDevUnk->QueryInterface(__uuidof(ID3D11Device), (void**)&pDev)) || !pDev) return;

	if (!gImmCtxHooksInstalled.exchange(1))
	{
		ID3D11DeviceContext* pImm = nullptr;
		pDev->GetImmediateContext(&pImm);
		if (pImm)
		{
			int n = HookOneContextVtable<0>(pImm);
			pImm->Release();
			MELog(L"[CrashFix] ImmediateContext vtable guards installed (%d new slots).", n);
		}
		else
		{
			gImmCtxHooksInstalled.store(0);
		}
	}

	if (!gDefCtxHooksInstalled.exchange(1))
	{
		ID3D11DeviceContext* pDef = nullptr;
		HRESULT hrDef = pDev->CreateDeferredContext(0, &pDef);
		if (SUCCEEDED(hrDef) && pDef)
		{
			int n = HookOneContextVtable<1>(pDef);
			pDef->Release();
			MELog(L"[CrashFix] DeferredContext vtable guards installed (%d new slots).", n);
		}
		else
		{
			MELog(L"[CrashFix] CreateDeferredContext(0) failed (hr=0x%08X); DefCtx guards unavailable.", (unsigned)hrDef);
			gDefCtxHooksInstalled.store(0);
		}
	}

	pDev->Release();
}

template<int Idx>
static void __fastcall hkViewSetter(void* pCtx, void* p2, UINT startSlot, UINT numViews, void** ppViews)
{
	SanitizeAndCallViewSetter(Idx, pCtx, p2, startSlot, numViews, ppViews);
}

static PFN_SetStageViews gHookViewSetters[MAX_VIEW_SETTERS] = {
	&hkViewSetter<0>,  &hkViewSetter<1>,  &hkViewSetter<2>,  &hkViewSetter<3>,
	&hkViewSetter<4>,  &hkViewSetter<5>,  &hkViewSetter<6>,  &hkViewSetter<7>,
	&hkViewSetter<8>,  &hkViewSetter<9>,  &hkViewSetter<10>, &hkViewSetter<11>,
	&hkViewSetter<12>, &hkViewSetter<13>, &hkViewSetter<14>, &hkViewSetter<15>,
	&hkViewSetter<16>, &hkViewSetter<17>, &hkViewSetter<18>, &hkViewSetter<19>,
};

static LONG CALLBACK D3D11ViewCrashVEH(PEXCEPTION_POINTERS ep)
{
	if (!ep || !ep->ExceptionRecord || !ep->ContextRecord)
		return EXCEPTION_CONTINUE_SEARCH;
	if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION)
		return EXCEPTION_CONTINUE_SEARCH;

	DWORD64 rip = ep->ContextRecord->Rip;
	const unsigned char* code = (const unsigned char*)rip;

	// Layer 1: Sekiro.exe CGView dereference (+0x10 or +0x18)
	if (AOBScanner::GetSingleton()->IsInTextSection((const void*)rip) &&
		AOBScanner::GetSingleton()->IsInTextSection((const void*)(rip + 12)))
	{
		static const unsigned char patStdTail[7] = { 0xEB, 0x02, 0x33, 0xD2, 0x48, 0x89, 0x10 };
		static const unsigned char patRtvTail[8] = { 0xEB, 0x03, 0x49, 0x8B, 0xD1, 0x48, 0x89, 0x10 };
		if (code[0] == 0x48 && code[1] == 0x8B && code[2] == 0x51 && (code[3] == 0x10 || code[3] == 0x18))
		{
			if (memcmp(code + 4, patStdTail, sizeof(patStdTail)) == 0)
			{
				int hit = gVehRecoveredCount.fetch_add(1) + 1;
				if (hit <= 10)
				{
					MELog(L"[CrashFix] VEH recovered invalid CGView deref at %p (rcx=0x%llX, off=0x%02X, hit#%d)",
						(void*)rip, (unsigned long long)ep->ContextRecord->Rcx, (unsigned)code[3], hit);
				}
				ep->ContextRecord->Rdx = 0;
				ep->ContextRecord->Rip = rip + 6;
				return EXCEPTION_CONTINUE_EXECUTION;
			}
			if (memcmp(code + 4, patRtvTail, sizeof(patRtvTail)) == 0)
			{
				int hit = gVehRecoveredCount.fetch_add(1) + 1;
				if (hit <= 10)
				{
					MELog(L"[CrashFix] VEH recovered invalid CGRTV deref at %p (rcx=0x%llX, off=0x%02X, hit#%d)",
						(void*)rip, (unsigned long long)ep->ContextRecord->Rcx, (unsigned)code[3], hit);
				}
				ep->ContextRecord->Rdx = 0;
				ep->ContextRecord->Rip = rip + 6;
				return EXCEPTION_CONTINUE_EXECUTION;
			}
		}
		return EXCEPTION_CONTINUE_SEARCH;
	}

	// Layer 2: d3d11.dll CContext::*SetShaderResources / UAV validation (Loop 1) & bind (Loop 2)
	if (gD3D11Base && rip >= gD3D11Base + 16 && rip + 12 <= gD3D11End)
	{
		static const unsigned char movRaxR8[7] = { 0x49, 0x8B, 0x80, 0x80, 0x00, 0x00, 0x00 };
		static const unsigned char movRsiR8[7] = { 0x49, 0x8B, 0xB0, 0x80, 0x00, 0x00, 0x00 };
		static const unsigned char movR13R14[7] = { 0x4D, 0x8B, 0xAE, 0x80, 0x00, 0x00, 0x00 };

		// 2a: Loop 1 short jz: test r8,r8 (4D 85 C0); je +disp8 (74 disp8); mov rax,[r8+0x80]
		if (code[-5] == 0x4D && code[-4] == 0x85 && code[-3] == 0xC0 && code[-2] == 0x74 &&
			memcmp(code, movRaxR8, sizeof(movRaxR8)) == 0)
		{
			signed char disp = (signed char)code[-1];
			if (disp >= 0x10 && rip + (DWORD64)disp + 4 <= gD3D11End)
			{
				int hit = gD3D11VehCount.fetch_add(1) + 1;
				if (hit <= 25)
				{
					MELog(L"[CrashFix] VEH skipped Loop1 corrupt ID3D11View inside d3d11.dll at %p (r8=0x%llX, disp=0x%02X, hit#%d)",
						(void*)rip, (unsigned long long)ep->ContextRecord->R8, (unsigned)(unsigned char)disp, hit);
				}
				ep->ContextRecord->Rip = rip + (DWORD64)disp;
				return EXCEPTION_CONTINUE_EXECUTION;
			}
		}

		// 2b: Inline Loop 2 near jz: test r8,r8 / test r14,r14; je +disp32 (0F 84 rel32); mov rsi,[r8+0x80] / mov r13,[r14+0x80]
		bool isInlineSrv = (code[-9] == 0x4D && code[-8] == 0x85 && code[-7] == 0xC0 && code[-6] == 0x0F && code[-5] == 0x84 &&
			memcmp(code, movRsiR8, sizeof(movRsiR8)) == 0);
		bool isInlineUav = (code[-9] == 0x4D && code[-8] == 0x85 && code[-7] == 0xF6 && code[-6] == 0x0F && code[-5] == 0x84 &&
			memcmp(code, movR13R14, sizeof(movR13R14)) == 0);
		if (isInlineSrv || isInlineUav)
		{
			INT32 disp32 = 0;
			memcpy(&disp32, code - 4, 4);
			if (disp32 >= 0x10 && disp32 < 0x1000 && rip + (DWORD64)disp32 + 4 <= gD3D11End)
			{
				int hit = gD3D11VehCount.fetch_add(1) + 1;
				if (hit <= 25)
				{
					MELog(L"[CrashFix] VEH skipped inline Loop2 corrupt ID3D11View inside d3d11.dll at %p (disp=0x%X, hit#%d)",
						(void*)rip, (unsigned)disp32, hit);
				}
				ep->ContextRecord->Rip = rip + (DWORD64)disp32;
				return EXCEPTION_CONTINUE_EXECUTION;
			}
		}

		// 2c: Cold Loop 2 bind target (e.g. d3d11+0x14be30): mov rsi,[r8+0x80] reached via test r8,r8; jne rel32
		if (memcmp(code, movRsiR8, sizeof(movRsiR8)) == 0)
		{
			DWORD64 maxBack = (rip > gD3D11Base + 16) ? (rip - (gD3D11Base + 16)) : 0;
			if (maxBack > 320) maxBack = 320;
			for (DWORD64 d = 12; d <= maxBack; d++)
			{
				const unsigned char* p = code - d;
				if (p[0] == 0x4D && p[1] == 0x85 && p[2] == 0xC0 && p[3] == 0x0F && p[4] == 0x85)
				{
					INT32 rel32 = 0;
					memcpy(&rel32, p + 5, 4);
					if ((INT64)(d - 9) == (INT64)rel32)
					{
						DWORD64 nullPath = (DWORD64)(p + 9);
						int hit = gD3D11VehCount.fetch_add(1) + 1;
						if (hit <= 25)
						{
							MELog(L"[CrashFix] VEH recovered Loop2 corrupt ID3D11View inside d3d11.dll at %p -> %p (r8=0x%llX, hit#%d)",
								(void*)rip, (void*)nullPath, (unsigned long long)ep->ContextRecord->R8, hit);
						}
						ep->ContextRecord->Rip = nullPath;
						return EXCEPTION_CONTINUE_EXECUTION;
					}
				}
			}
		}
	}
	return EXCEPTION_CONTINUE_SEARCH;
}

void ApplyD3D11NullViewCrashFix()
{
	HMODULE hD3D11 = GetModuleHandleW(L"d3d11.dll");
	if (!hD3D11) hD3D11 = LoadLibraryW(L"d3d11.dll");
	if (hD3D11)
	{
		MODULEINFO mi = {};
		if (GetModuleInformation(GetCurrentProcess(), hD3D11, &mi, sizeof(mi)))
		{
			gD3D11Base = (ULONG_PTR)mi.lpBaseOfDll;
			gD3D11End = gD3D11Base + mi.SizeOfImage;
		}
	}

	static const unsigned char srvAob[36] = {
		0x40, 0x53, 0x48, 0x81, 0xEC, 0x30, 0x04, 0x00, 0x00, 0x48, 0x8B, 0x05,
		0x00, 0x00, 0x00, 0x00, 0x48, 0x33, 0xC4, 0x48, 0x89, 0x84, 0x24, 0x20,
		0x04, 0x00, 0x00, 0x45, 0x8B, 0xD1, 0x41, 0x8B, 0xD8, 0x4C, 0x8B, 0xD9
	};
	static const unsigned char srvMask[36] = {
		0,0,0,0,0,0,0,0,0,0,0,0,
		1,1,1,1,0,0,0,0,0,0,0,0,
		0,0,0,0,0,0,0,0,0,0,0,0
	};
	static const unsigned char uavAob[33] = {
		0x40, 0x53, 0x48, 0x81, 0xEC, 0x80, 0x00, 0x00, 0x00, 0x48, 0x8B, 0x05,
		0x00, 0x00, 0x00, 0x00, 0x48, 0x33, 0xC4, 0x48, 0x89, 0x44, 0x24, 0x70,
		0x45, 0x8B, 0xD1, 0x41, 0x8B, 0xD8, 0x4C, 0x8B, 0xD9
	};
	static const unsigned char uavMask[33] = {
		0,0,0,0,0,0,0,0,0,0,0,0,
		1,1,1,1,0,0,0,0,0,0,0,0,
		0,0,0,0,0,0,0,0,0
	};
	static const unsigned char checkBytes[8] = { 0x48, 0x85, 0xC9, 0x74, 0x06, 0x48, 0x8B, 0x51 };

	int hooked = 0;
	auto tryHook = [&](void* addr, size_t checkOff) {
		if (hooked >= MAX_VIEW_SETTERS) return;
		const unsigned char* fn = (const unsigned char*)addr;
		if (memcmp(fn + checkOff, checkBytes, sizeof(checkBytes)) != 0)
			return;
		if (fn[checkOff + 8] != 0x10 && fn[checkOff + 8] != 0x18)
			return;
		int idx = hooked;
		if (MH_CreateHook(addr, (LPVOID)gHookViewSetters[idx], reinterpret_cast<LPVOID*>(&gOrigViewSetters[idx])) == MH_OK &&
			MH_EnableHook(addr) == MH_OK)
		{
			hooked++;
			MELog(L"[CrashFix] Hooked D3D11 view setter[%d] at %p (off=0x%02X)", idx, addr, (unsigned)fn[checkOff + 8]);
		}
	};

	for (void* addr : AOBScanner::GetSingleton()->ScanAllMasked(srvAob, srvMask, sizeof(srvAob)))
		tryHook(addr, 0x45);
	for (void* addr : AOBScanner::GetSingleton()->ScanAllMasked(uavAob, uavMask, sizeof(uavAob)))
		tryHook(addr, 0x44);

	if (!gVehHandle)
		gVehHandle = AddVectoredExceptionHandler(1, D3D11ViewCrashVEH);
	MELog(L"[CrashFix] D3D11 Null/Invalid-View guard v2 active (%d wrapper hooks, d3d11=0x%llX..0x%llX, VEH=%p)",
		hooked, (unsigned long long)gD3D11Base, (unsigned long long)gD3D11End, gVehHandle);
}

static void FormatModuleOffset(const void* addr, wchar_t* out, size_t cap)
{
	HMODULE hm = NULL;
	if (addr && GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)addr, &hm) && hm)
	{
		wchar_t modPath[MAX_PATH] = {};
		GetModuleFileNameW(hm, modPath, MAX_PATH);
		wchar_t* base = wcsrchr(modPath, L'\\');
		const wchar_t* nm = base ? (base + 1) : modPath;
		ULONG_PTR rva = (ULONG_PTR)addr - (ULONG_PTR)hm;
		_snwprintf(out, cap - 1, L"%ls+0x%llX", nm, (unsigned long long)rva);
		out[cap - 1] = L'\0';
		return;
	}
	_snwprintf(out, cap - 1, L"%p", addr);
	out[cap - 1] = L'\0';
}

void LogCrashForensics(EXCEPTION_POINTERS* ep)
{
	if (!ep || !ep->ExceptionRecord) return;
	const DWORD tid = GetCurrentThreadId();
	if (InterlockedCompareExchange(&gCrashOwnerTid, (LONG)tid, 0) != 0)
		return;

	wchar_t modLoc[128] = L"unknown";
	FormatModuleOffset(ep->ExceptionRecord->ExceptionAddress, modLoc, 128);

	wchar_t metaLine[256] = {};
	_snwprintf(metaLine, 255, L"launch_id=%hs daemon_session_id=%hs",
		gLaunchId.empty() ? "unknown" : gLaunchId.c_str(),
		gDaemonSessionId.empty() ? "standalone" : gDaemonSessionId.c_str());
	metaLine[255] = L'\0';

	wchar_t header[512];
	_snwprintf(header, 511,
		L"[CRASH] code=0x%08X at %ls (%p) tid=%lu setter_san=%d ctx_blk=%d veh_l1=%d veh_l2=%d",
		ep->ExceptionRecord->ExceptionCode, modLoc, ep->ExceptionRecord->ExceptionAddress,
		tid, gSanitizedCount.load(), gCtxSanitizedCount.load(),
		gVehRecoveredCount.load(), gD3D11VehCount.load());
	header[511] = L'\0';
	MELogRawCrashLockFree(header);

	wchar_t ctxLine[512] = {};
	if (ep->ContextRecord)
	{
		CONTEXT* c = ep->ContextRecord;
		_snwprintf(ctxLine, 511,
			L"[CRASH-REGS] RIP=0x%llX RAX=0x%llX RCX=0x%llX RDX=0x%llX RBX=0x%llX RSP=0x%llX RBP=0x%llX R8=0x%llX R9=0x%llX R12=0x%llX",
			(unsigned long long)c->Rip, (unsigned long long)c->Rax, (unsigned long long)c->Rcx,
			(unsigned long long)c->Rdx, (unsigned long long)c->Rbx, (unsigned long long)c->Rsp,
			(unsigned long long)c->Rbp, (unsigned long long)c->R8, (unsigned long long)c->R9,
			(unsigned long long)c->R12);
		ctxLine[511] = L'\0';
		MELogRawCrashLockFree(ctxLine);
	}

	// Unwind the FAULTING thread context (never RtlCaptureStackBackTrace which captures the handler itself)
	void* frames[16] = {};
	USHORT nFrames = 0;
	if (ep->ContextRecord)
	{
		CONTEXT uc = *ep->ContextRecord;
		for (USHORT i = 0; i < 16; i++)
		{
			if (uc.Rip < 0x10000ULL || uc.Rip > 0x00007FFFFFFFFFFFULL) break;
			frames[nFrames++] = (void*)uc.Rip;
			DWORD64 prevRip = uc.Rip;
			DWORD64 prevRsp = uc.Rsp;
			DWORD64 imgBase = 0;
			PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry(uc.Rip, &imgBase, nullptr);
			if (!rf)
			{
				if (uc.Rsp < 0x10000ULL || uc.Rsp > 0x00007FFFFFFFFFFFULL || (uc.Rsp & 7ULL) != 0)
					break;
				MEMORY_BASIC_INFORMATION mbi = {};
				if (!VirtualQuery((LPCVOID)uc.Rsp, &mbi, sizeof(mbi)) ||
					mbi.State != MEM_COMMIT ||
					(mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0 ||
					(mbi.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) == 0 ||
					(uc.Rsp + 8) > ((DWORD64)mbi.BaseAddress + mbi.RegionSize))
				{
					break;
				}
				// Leaf function return address at [RSP]
				uc.Rip = *(DWORD64*)uc.Rsp;
				uc.Rsp += 8;
			}
			else
			{
				PVOID handlerData = nullptr;
				DWORD64 establisher = 0;
				RtlVirtualUnwind(UNW_FLAG_NHANDLER, imgBase, uc.Rip, rf, &uc, &handlerData, &establisher, nullptr);
			}
			if (uc.Rip == 0 || (uc.Rip == prevRip && uc.Rsp == prevRsp))
				break;
		}
	}

	wchar_t crashPath[MAX_PATH] = {};
	DWORD n = GetModuleFileNameW(NULL, crashPath, MAX_PATH);
	if (n > 0 && n < MAX_PATH)
	{
		wchar_t* slash = wcsrchr(crashPath, L'\\');
		if (slash) slash[1] = L'\0';
		wcsncat(crashPath, L"telemetry_logs", MAX_PATH - lstrlenW(crashPath) - 1);
		CreateDirectoryW(crashPath, nullptr);
		wcsncat(crashPath, L"\\last_crash_forensics.log", MAX_PATH - lstrlenW(crashPath) - 1);
	}
	else
	{
		wcscpy(crashPath, L"last_crash_forensics.log");
	}

	HANDLE hf = CreateFileW_BypassHook(crashPath, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
	auto emitOnlyFile = [&](const wchar_t* s) {
		if (hf == INVALID_HANDLE_VALUE || !s) return;
		char u8[768];
		int bytes = WideCharToMultiByte(CP_UTF8, 0, s, -1, u8, sizeof(u8) - 3, nullptr, nullptr);
		if (bytes > 1)
		{
			u8[bytes - 1] = '\r'; u8[bytes] = '\n';
			DWORD w = 0;
			WriteFile(hf, u8, (DWORD)(bytes + 1), &w, nullptr);
		}
	};

	emitOnlyFile(metaLine);
	emitOnlyFile(header);
	if (ctxLine[0]) emitOnlyFile(ctxLine);
	for (USHORT i = 0; i < nFrames; i++)
	{
		wchar_t fline[200], mloc[128];
		FormatModuleOffset(frames[i], mloc, 128);
		_snwprintf(fline, 199, L"[CRASH-STACK %2u] %ls (%p)", (unsigned)i, mloc, frames[i]);
		fline[199] = L'\0';
		MELogRawCrashLockFree(fline);
		emitOnlyFile(fline);
	}
	if (hf != INVALID_HANDLE_VALUE)
	{
		FlushFileBuffers(hf);
		CloseHandle(hf);
	}
}

static void OpenPerfLog()
{
	if (!gLogTelemetry || gPerfFile != INVALID_HANDLE_VALUE) return;
	wchar_t dir[MAX_PATH] = { 0 };
	DWORD n = GetModuleFileNameW(NULL, dir, MAX_PATH);
	if (n > 0 && n < MAX_PATH)
	{
		wchar_t* slash = wcsrchr(dir, L'\\');
		if (slash) slash[1] = L'\0';
	}
	else
	{
		wcscpy(dir, L".\\");
	}

	gTelemAnchor.InitNow();
	gLastFlushQpcS = 0.0;
	wchar_t daemonJsonPath[MAX_PATH] = { 0 };
	_snwprintf(daemonJsonPath, MAX_PATH - 1, L"%lstelemetry_logs\\active_daemon.json", dir);
	gDaemonSessionId = TelemetryV2::ResolveDaemonSessionId(
		daemonJsonPath, gTelemAnchor.utcStartUnixMs / 1000LL, 12 * 3600LL, gDaemonSessionLive);
	gLaunchId = TelemetryV2::GenerateUuidV4();
	gBucketSeq = TelemetryV2::SequenceGenerator{};
	gFrameSeq = TelemetryV2::SequenceGenerator{};
	gBucketFrameMs.clear();
	gSessionTail.Reset();
	gHitchLoggedCount = 0;
	gHitchDroppedCount = 0;

	wchar_t path[MAX_PATH] = { 0 };
	_snwprintf(path, MAX_PATH - 1, L"%lssekiro_perf.csv", dir);
	gPerfFile = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
		nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (gPerfFile != INVALID_HANDLE_VALUE)
	{
		char meta[448];
		int mlen = _snprintf(meta, sizeof(meta) - 1,
			"# schema=%u;daemon_session_id=%s;daemon_live=%d;launch_id=%s;pid=%lu;qpc_freq=%lld;qpc_start=%lld;utc_start=%s;p99_rule=nearest_rank_ceil;low1_min_tail=%zu;low01_min_tail=%zu;ring_policy=overwrite_oldest;tail_cap=%zu\r\n",
			TelemetryV2::kSchemaVersion, gDaemonSessionId.c_str(), gDaemonSessionLive ? 1 : 0, gLaunchId.c_str(),
			GetCurrentProcessId(),
			(long long)gTelemAnchor.qpcFreq, (long long)gTelemAnchor.qpcStart,
			gTelemAnchor.utcStartIso.c_str(),
			TelemetryV2::kMinTailObs, TelemetryV2::kMinTailObs, gSessionTail.Capacity());
		DWORD w = 0;
		if (mlen > 0) WriteFile(gPerfFile, meta, (DWORD)mlen, &w, nullptr);
		const char* hdr = "daemon_session_id,launch_id,seq_id,qpc_rel_s,qpc_discont_cnt,frames,avg_fps,avg_ms,p99_ms,p99_valid,one_pct_low_fps,low1_valid,point1_pct_low_fps,low01_valid,max_ms,work_ms,upscale_ms,pace_wait_ms,present_ms,other_overhead_ms,hotkey_io_ms,setter_sanitized,ctx_blocked,veh_l1,veh_l2,upscale_mode,ring_overflow_cnt,tail_evicted_cnt,hitch_dropped_cnt,seq_overflow_cnt\r\n";
		WriteFile(gPerfFile, hdr, (DWORD)strlen(hdr), &w, nullptr);
		FlushFileBuffers(gPerfFile);
	}

	wchar_t hitchPath[MAX_PATH] = { 0 };
	_snwprintf(hitchPath, MAX_PATH - 1, L"%lssekiro_hitches.csv", dir);
	gHitchFile = CreateFileW(hitchPath, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
		nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (gHitchFile != INVALID_HANDLE_VALUE)
	{
		char hmeta[320];
		int hmlen = _snprintf(hmeta, sizeof(hmeta) - 1,
			"# schema=%u;daemon_session_id=%s;launch_id=%s;pid=%lu;utc_start=%s;max_hitches=%d\r\n",
			TelemetryV2::kSchemaVersion, gDaemonSessionId.c_str(), gLaunchId.c_str(), GetCurrentProcessId(),
			gTelemAnchor.utcStartIso.c_str(), TelemetryV2::kDefaultMaxHitches);
		DWORD w = 0;
		if (hmlen > 0) WriteFile(gHitchFile, hmeta, (DWORD)hmlen, &w, nullptr);
		const char* hhdr = "daemon_session_id,launch_id,frame_seq,qpc_rel_s,dt_ms,work_ms,upscale_ms,pace_wait_ms,present_ms,other_overhead_ms,freeze_flag,setter_sanitized,ctx_blocked,veh_l1,veh_l2,upscale_mode\r\n";
		WriteFile(gHitchFile, hhdr, (DWORD)strlen(hhdr), &w, nullptr);
		FlushFileBuffers(gHitchFile);
	}
}

static void FlushStatsLocked(double qpcRelS)
{
	if (!gLogTelemetry || gPerfFile == INVALID_HANDLE_VALUE)
		return;

	std::vector<TelemetryV2::FrameRecord> drained;
	gFrameRing.DrainAll(drained);
	for (const auto& rec : drained)
	{
		gBucketFrameMs.push_back(rec.dtMs);
		gSumWorkMs += rec.workMs;
		gSumUpscaleMs += rec.upscaleMs;
		gSumWaitMs += rec.paceWaitMs;
		gSumPresentMs += rec.presentMs;
		gSumOtherMs += rec.otherOverheadMs;
		gSumHotkeyIoMs += rec.hotkeyIoMs;
		gSessionTail.Push(rec.dtMs);
	}
	if (gBucketFrameMs.empty())
		return;

	TelemetryV2::WindowStats bStats = TelemetryV2::ComputeWindowStatsFast(gBucketFrameMs, gSortScratch);
	TelemetryV2::WindowStats sStats = TelemetryV2::ComputeWindowStatsFast(gSessionTail.RawUnordered(), gSortScratch);
	size_t n = bStats.n;

	uint64_t seqId = 0;
	gBucketSeq.Next(seqId);

	double workMs = gSumWorkMs / (double)n;
	double upMs   = gSumUpscaleMs / (double)n;
	double waitMs = gSumWaitMs / (double)n;
	double presMs = gSumPresentMs / (double)n;
	double othMs  = gSumOtherMs / (double)n;
	double hkMs   = gSumHotkeyIoMs / (double)n;

	int setSan = gSanitizedCount.load();
	int ctxBlk = gCtxSanitizedCount.load();
	int vehL1  = gVehRecoveredCount.load();
	int vehL2  = gD3D11VehCount.load();
	int upMode = gUpscalerActive.load(std::memory_order_acquire) ? (int)gUpscalerCfg.mode : -1;
	uint64_t ringOv = gFrameRing.OverflowCount();
	uint64_t tailEv = gSessionTail.EvictedCount();
	uint64_t seqOv = gBucketSeq.overflowCount + gFrameSeq.overflowCount;

	char low1Str[24] = "";
	char low01Str[24] = "";
	if (sStats.low1Valid)  _snprintf(low1Str, sizeof(low1Str) - 1, "%.2f", sStats.onePctLowFps);
	if (sStats.low01Valid) _snprintf(low01Str, sizeof(low01Str) - 1, "%.2f", sStats.point1PctLowFps);

	char line[640];
	int len = _snprintf(line, sizeof(line) - 1,
		"%s,%s,%llu,%.3f,%llu,%zu,%.2f,%.3f,%.3f,%d,%s,%d,%s,%d,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%d,%d,%d,%d,%d,%llu,%llu,%llu,%llu\r\n",
		gDaemonSessionId.c_str(), gLaunchId.c_str(), (unsigned long long)seqId, qpcRelS,
		(unsigned long long)gTelemAnchor.discontinuityCount,
		n, bStats.avgFps, bStats.avgMs, bStats.p99Ms, bStats.p99Valid ? 1 : 0,
		low1Str, sStats.low1Valid ? 1 : 0,
		low01Str, sStats.low01Valid ? 1 : 0,
		bStats.maxMs, workMs, upMs, waitMs, presMs, othMs, hkMs,
		setSan, ctxBlk, vehL1, vehL2, upMode,
		(unsigned long long)ringOv, (unsigned long long)tailEv, (unsigned long long)gHitchDroppedCount, (unsigned long long)seqOv);
	if (len > 0)
	{
		DWORD w = 0;
		WriteFile(gPerfFile, line, (DWORD)len, &w, nullptr);
	}
	gBucketFrameMs.clear();
	gSumWorkMs = 0.0;
	gSumUpscaleMs = 0.0;
	gSumWaitMs = 0.0;
	gSumPresentMs = 0.0;
	gSumOtherMs = 0.0;
	gSumHotkeyIoMs = 0.0;
}

static void UpdateSwapChainState(IDXGISwapChain* pSwapChain)
{
	if (!pSwapChain) return;
	DXGI_SWAP_CHAIN_DESC scDesc = {};
	if (SUCCEEDED(pSwapChain->GetDesc(&scDesc)))
	{
		bool isFlip = (scDesc.SwapEffect == DXGI_SWAP_EFFECT_FLIP_DISCARD ||
			scDesc.SwapEffect == DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL);
		bool hasTearing = (scDesc.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) != 0;
		gActiveSwapIsFlip.store(isFlip);
		gActiveSwapHasTearing.store(hasTearing);
		gFlipTearingEligible.store(isFlip && hasTearing && gFactoryTearingSupported.load());
		MELog(L"[DXGI] Active SwapChain: %ux%u Windowed=%d Buffers=%u SwapEffect=%u Flags=0x%X Refresh=%u/%u (Flip=%d Tearing=%d)",
			scDesc.BufferDesc.Width, scDesc.BufferDesc.Height, (int)scDesc.Windowed,
			scDesc.BufferCount, (unsigned)scDesc.SwapEffect, scDesc.Flags,
			scDesc.BufferDesc.RefreshRate.Numerator, scDesc.BufferDesc.RefreshRate.Denominator,
			(int)isFlip, (int)gFlipTearingEligible.load());
	}
}

static bool CanUpgradeToFlipModel(const DXGI_SWAP_CHAIN_DESC* d)
{
	if (!d)
		return false;
	// Reject tiny 1x1 dummy swapchains, but allow 0x0 auto-sized window swapchains
	if ((d->BufferDesc.Width > 0 && d->BufferDesc.Width <= 16) ||
		(d->BufferDesc.Height > 0 && d->BufferDesc.Height <= 16))
		return false;
	if (d->SampleDesc.Count != 1 || d->SampleDesc.Quality != 0)
		return false;
	if ((d->BufferUsage & DXGI_USAGE_RENDER_TARGET_OUTPUT) == 0)
		return false;
	if (d->BufferDesc.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
		d->BufferDesc.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB)
		return false;
	return true;
}

static HRESULT STDMETHODCALLTYPE hkCreateSwapChain(
	IDXGIFactory* pFactory, IUnknown* pDevice, DXGI_SWAP_CHAIN_DESC* pDesc, IDXGISwapChain** ppSwapChain);

static bool TryHookCreateSwapChainAddr(void* addr, const wchar_t* label)
{
	if (!addr) return false;
	std::lock_guard<std::mutex> lk(gDxgiHookMutex);
	for (void* p : gHookedSwapCreators)
		if (p == addr) return false;
	if (MH_CreateHook(addr, (LPVOID)&hkCreateSwapChain, reinterpret_cast<LPVOID*>(&fpOriginalCreateSwapChain)) == MH_OK &&
		MH_EnableHook(addr) == MH_OK)
	{
		gHookedSwapCreators.push_back(addr);
		MELog(L"[DXGI] Hooked %ls::CreateSwapChain at %p", label, addr);
		return true;
	}
	return false;
}

static HRESULT STDMETHODCALLTYPE hkGetBuffer(IDXGISwapChain* pSwapChain, UINT Buffer, REFIID riid, void** ppSurface)
{
	if (!gTlsInInternalFsr && pSwapChain == gMainSwapChain && Buffer == 0 &&
		gUpscalerActive.load(std::memory_order_acquire))
	{
		ID3D11Texture2D* rt = nullptr;
		{
			std::lock_guard<std::mutex> lk(gFsrMutex);
			if (gUpscaler.lowResRT)
			{
				rt = gUpscaler.lowResRT;
				rt->AddRef();
			}
		}
		if (rt)
		{
			HRESULT hr = rt->QueryInterface(riid, ppSurface);
			rt->Release();
			return hr;
		}
	}
	return fpOriginalGetBuffer(pSwapChain, Buffer, riid, ppSurface);
}

static HRESULT STDMETHODCALLTYPE hkGetDesc(IDXGISwapChain* pSwapChain, DXGI_SWAP_CHAIN_DESC* pDesc)
{
	HRESULT hr = fpOriginalGetDesc(pSwapChain, pDesc);
	UINT rw = gAtomicRenderW.load(std::memory_order_acquire);
	UINT rh = gAtomicRenderH.load(std::memory_order_acquire);
	if (SUCCEEDED(hr) && pSwapChain == gMainSwapChain && gUpscalerActive.load(std::memory_order_acquire) && pDesc && rw > 0 && rh > 0)
	{
		pDesc->BufferDesc.Width = rw;
		pDesc->BufferDesc.Height = rh;
	}
	return hr;
}

static HRESULT STDMETHODCALLTYPE hkSetFullscreenState(IDXGISwapChain* pSwapChain, BOOL Fullscreen, IDXGIOutput* pTarget)
{
	if (pSwapChain == gMainSwapChain && gUpscalerActive.load(std::memory_order_acquire) && Fullscreen)
	{
		MELog(L"[Upscaler] Intercepted SetFullscreenState(TRUE) -> keeping borderless output.");
		return S_OK;
	}
	return fpOriginalSetFullscreenState(pSwapChain, Fullscreen, pTarget);
}

static HRESULT STDMETHODCALLTYPE hkResizeTarget(IDXGISwapChain* pSwapChain, const DXGI_MODE_DESC* pNewTargetParameters)
{
	if (pSwapChain == gMainSwapChain && gUpscalerActive.load(std::memory_order_acquire))
	{
		if (pNewTargetParameters)
			MELog(L"[Upscaler] Ignored ResizeTarget(%ux%u) to preserve %ux%u borderless output.",
				pNewTargetParameters->Width, pNewTargetParameters->Height, gUpscaler.outW, gUpscaler.outH);
		return S_OK;
	}
	return fpOriginalResizeTarget(pSwapChain, pNewTargetParameters);
}

static HRESULT STDMETHODCALLTYPE hkCreateSwapChainForHwnd(
	IDXGIFactory2* pFactory, IUnknown* pDevice, HWND hWnd,
	const DXGI_SWAP_CHAIN_DESC1* pDesc, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* pFsDesc,
	IDXGIOutput* pOutput, IDXGISwapChain1** ppSwapChain)
{
	if (!IsDummyDxgiThread() && pDesc)
	{
		MELog(L"[DXGI] CreateSwapChainForHwnd req: %ux%u Fmt=%u Buffers=%u SwapEffect=%u Sample=(%u,%u) Flags=0x%X",
			pDesc->Width, pDesc->Height, (unsigned)pDesc->Format,
			pDesc->BufferCount, (unsigned)pDesc->SwapEffect,
			pDesc->SampleDesc.Count, pDesc->SampleDesc.Quality, pDesc->Flags);
	}
	if (!IsDummyDxgiThread() && pDesc)
	{
		UINT reqW = pDesc->Width, reqH = pDesc->Height;
		if ((reqW == 0 || reqH == 0) && hWnd)
		{
			RECT rc = {};
			if (GetClientRect(hWnd, &rc)) { reqW = (UINT)(rc.right - rc.left); reqH = (UINT)(rc.bottom - rc.top); }
		}
		FsrTargetGeom fsrG;
		if (PrepareFsrSwapChainGeom(hWnd, reqW, reqH, pDesc->SampleDesc.Count, fsrG))
		{
			DXGI_SWAP_CHAIN_DESC1 modDesc = *pDesc;
			modDesc.Width = fsrG.physW;
			modDesc.Height = fsrG.physH;
			if (!gUseFlipModel)
			{
				modDesc.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
				modDesc.Flags &= ~DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
			}
			DXGI_SWAP_CHAIN_FULLSCREEN_DESC fsWin = {};
			if (pFsDesc) fsWin = *pFsDesc;
			fsWin.Windowed = TRUE;
			HRESULT hr = fpOriginalCreateSwapChainForHwnd(pFactory, pDevice, hWnd, &modDesc, pFsDesc ? &fsWin : nullptr, pOutput, ppSwapChain);
			if (SUCCEEDED(hr) && ppSwapChain && *ppSwapChain)
			{
				FinalizeFsrSwapChain(*ppSwapChain, pDevice, fsrG, modDesc.Format);
				gDeviceLatencyConfigured.store(false);
				return hr;
			}
		}
	}
	if (IsDummyDxgiThread() || !gUseFlipModel || !pDesc)
		return fpOriginalCreateSwapChainForHwnd(pFactory, pDevice, hWnd, pDesc, pFsDesc, pOutput, ppSwapChain);

	if (pDesc->Width > 16 && pDesc->Height > 16 && pDesc->SampleDesc.Count == 1 &&
		pDesc->SampleDesc.Quality == 0 &&
		pDesc->Format != DXGI_FORMAT_R8G8B8A8_UNORM_SRGB &&
		pDesc->Format != DXGI_FORMAT_B8G8R8A8_UNORM_SRGB)
	{
		DXGI_SWAP_CHAIN_DESC1 modDesc = *pDesc;
		if (modDesc.BufferCount < 2) modDesc.BufferCount = 2;
		modDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
		if (gFactoryTearingSupported.load()) modDesc.Flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
		HRESULT hr = fpOriginalCreateSwapChainForHwnd(pFactory, pDevice, hWnd, &modDesc, pFsDesc, pOutput, ppSwapChain);
		if (SUCCEEDED(hr) && ppSwapChain && *ppSwapChain)
		{
			MELog(L"[DXGI] Upgraded ForHwnd SwapChain to FLIP_DISCARD (Buffers=%u, Flags=0x%X)", modDesc.BufferCount, modDesc.Flags);
			gDeviceLatencyConfigured.store(false);
			return hr;
		}
	}
	return fpOriginalCreateSwapChainForHwnd(pFactory, pDevice, hWnd, pDesc, pFsDesc, pOutput, ppSwapChain);
}

static bool TryHookCreateSwapChainForHwndAddr(void* addr, const wchar_t* label)
{
	if (!addr) return false;
	std::lock_guard<std::mutex> lk(gDxgiHookMutex);
	for (void* p : gHookedSwapCreators)
		if (p == addr) return false;
	if (MH_CreateHook(addr, (LPVOID)&hkCreateSwapChainForHwnd, reinterpret_cast<LPVOID*>(&fpOriginalCreateSwapChainForHwnd)) == MH_OK &&
		MH_EnableHook(addr) == MH_OK)
	{
		gHookedSwapCreators.push_back(addr);
		MELog(L"[DXGI] Hooked %ls::CreateSwapChainForHwnd at %p", label, addr);
		return true;
	}
	return false;
}

static void HookFactoryInstance(IUnknown* pUnk, const wchar_t* srcLabel)
{
	if (!pUnk) return;
	IDXGIFactory5* pF5 = nullptr;
	if (SUCCEEDED(pUnk->QueryInterface(AGY_IID_IDXGIFactory5, (void**)&pF5)) && pF5)
	{
		BOOL allowTearing = FALSE;
		if (SUCCEEDED(pF5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allowTearing, sizeof(allowTearing))))
			gFactoryTearingSupported.store(allowTearing != FALSE);
		pF5->Release();
	}
	IDXGIFactory* pF0 = nullptr;
	if (SUCCEEDED(pUnk->QueryInterface(AGY_IID_IDXGIFactory, (void**)&pF0)) && pF0)
	{
		void** vtbl = *(void***)pF0;
		HMODULE hm = NULL; wchar_t mod[MAX_PATH] = {};
		if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)vtbl[10], &hm))
			GetModuleFileNameW(hm, mod, MAX_PATH);
		MELog(L"[DXGI] Inspect %ls Factory0=%p vtbl=%p CreateSwapChain=%p (%ls)", srcLabel, pF0, vtbl, vtbl[10], mod);
		TryHookCreateSwapChainAddr(vtbl[10], srcLabel);
		pF0->Release();
	}
	IDXGIFactory2* pF2 = nullptr;
	if (SUCCEEDED(pUnk->QueryInterface(__uuidof(IDXGIFactory2), (void**)&pF2)) && pF2)
	{
		void** vtbl2 = *(void***)pF2;
		TryHookCreateSwapChainForHwndAddr(vtbl2[15], srcLabel);
		pF2->Release();
	}
}

static HRESULT WINAPI hkCreateDXGIFactory(REFIID riid, void** ppFactory)
{
	HRESULT hr = fpOriginalCreateDXGIFactory(riid, ppFactory);
	if (!IsDummyDxgiThread() && SUCCEEDED(hr) && ppFactory && *ppFactory)
	{
		MELog(L"[DXGI] Intercepted game CreateDXGIFactory call");
		HookFactoryInstance((IUnknown*)*ppFactory, L"GameFactory0");
	}
	return hr;
}

static HRESULT WINAPI hkCreateDXGIFactory1(REFIID riid, void** ppFactory)
{
	HRESULT hr = fpOriginalCreateDXGIFactory1(riid, ppFactory);
	if (!IsDummyDxgiThread() && SUCCEEDED(hr) && ppFactory && *ppFactory)
	{
		MELog(L"[DXGI] Intercepted game CreateDXGIFactory1 call");
		HookFactoryInstance((IUnknown*)*ppFactory, L"GameFactory1");
	}
	return hr;
}

static HRESULT WINAPI hkD3D11CreateDeviceAndSwapChain(
	IDXGIAdapter* pAdapter, D3D_DRIVER_TYPE DriverType, HMODULE Software, UINT Flags,
	const D3D_FEATURE_LEVEL* pFeatureLevels, UINT FeatureLevels, UINT SDKVersion,
	const DXGI_SWAP_CHAIN_DESC* pSwapChainDesc, IDXGISwapChain** ppSwapChain,
	ID3D11Device** ppDevice, D3D_FEATURE_LEVEL* pFeatureLevel, ID3D11DeviceContext** ppImmediateContext)
{
	if (!IsDummyDxgiThread() && pSwapChainDesc)
	{
		MELog(L"[DXGI] D3D11CreateDeviceAndSwapChain req: %ux%u Fmt=%u Windowed=%d Buffers=%u SwapEffect=%u Flags=0x%X",
			pSwapChainDesc->BufferDesc.Width, pSwapChainDesc->BufferDesc.Height,
			(unsigned)pSwapChainDesc->BufferDesc.Format, (int)pSwapChainDesc->Windowed,
			pSwapChainDesc->BufferCount, (unsigned)pSwapChainDesc->SwapEffect, pSwapChainDesc->Flags);
	}
	if (!IsDummyDxgiThread() && pSwapChainDesc)
	{
		FsrTargetGeom fsrG;
		if (PrepareFsrSwapChainGeom(pSwapChainDesc->OutputWindow, pSwapChainDesc->BufferDesc.Width, pSwapChainDesc->BufferDesc.Height, pSwapChainDesc->SampleDesc.Count, fsrG))
		{
			DXGI_SWAP_CHAIN_DESC modDesc = *pSwapChainDesc;
			modDesc.BufferDesc.Width = fsrG.physW;
			modDesc.BufferDesc.Height = fsrG.physH;
			modDesc.Windowed = TRUE;
			if (!gUseFlipModel)
			{
				modDesc.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
				modDesc.Flags &= ~DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
			}
			HRESULT hr = fpOriginalD3D11CreateDeviceAndSwapChain(pAdapter, DriverType, Software, Flags,
				pFeatureLevels, FeatureLevels, SDKVersion, &modDesc, ppSwapChain, ppDevice, pFeatureLevel, ppImmediateContext);
			if (SUCCEEDED(hr) && ppSwapChain && *ppSwapChain && ppDevice && *ppDevice)
			{
				FinalizeFsrSwapChain(*ppSwapChain, *ppDevice, fsrG, modDesc.BufferDesc.Format);
				gDeviceLatencyConfigured.store(false);
				return hr;
			}
		}
	}
	if (!IsDummyDxgiThread() && gUseFlipModel && pSwapChainDesc && CanUpgradeToFlipModel(pSwapChainDesc))
	{
		DXGI_SWAP_CHAIN_DESC modDesc = *pSwapChainDesc;
		if (modDesc.BufferCount < 2) modDesc.BufferCount = 2;
		modDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
		if (gFactoryTearingSupported.load()) modDesc.Flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
		HRESULT hr = fpOriginalD3D11CreateDeviceAndSwapChain(pAdapter, DriverType, Software, Flags,
			pFeatureLevels, FeatureLevels, SDKVersion, &modDesc, ppSwapChain, ppDevice, pFeatureLevel, ppImmediateContext);
		if (SUCCEEDED(hr))
		{
			gDeviceLatencyConfigured.store(false);
			return hr;
		}
	}
	return fpOriginalD3D11CreateDeviceAndSwapChain(pAdapter, DriverType, Software, Flags,
		pFeatureLevels, FeatureLevels, SDKVersion, pSwapChainDesc, ppSwapChain, ppDevice, pFeatureLevel, ppImmediateContext);
}

void InstallEarlyDXGIHooks(bool useFlipModel)
{
	gUseFlipModel = useFlipModel;
	if (!useFlipModel && gUpscalerCfg.mode == UpscaleMode::Off) return;
	HMODULE hDXGI = GetModuleHandleW(L"dxgi.dll");
	if (!hDXGI) hDXGI = LoadLibraryW(L"dxgi.dll");
	HMODULE hD3D11 = GetModuleHandleW(L"d3d11.dll");
	if (!hD3D11) hD3D11 = LoadLibraryW(L"d3d11.dll");
	if (hDXGI)
	{
		auto pCDF = (PFN_CreateDXGIFactory)GetProcAddress(hDXGI, "CreateDXGIFactory");
		auto pCDF1 = (PFN_CreateDXGIFactory)GetProcAddress(hDXGI, "CreateDXGIFactory1");
		if (pCDF)
		{
			gDummyDxgiThreadId.store(GetCurrentThreadId());
			IDXGIFactory* pFac = nullptr;
			if (SUCCEEDED(pCDF(AGY_IID_IDXGIFactory, (void**)&pFac)) && pFac)
			{
				HookFactoryInstance(pFac, L"EarlyFactory0");
				pFac->Release();
			}
			gDummyDxgiThreadId.store(0);
			if (MH_CreateHook((LPVOID)pCDF, (LPVOID)&hkCreateDXGIFactory, reinterpret_cast<LPVOID*>(&fpOriginalCreateDXGIFactory)) == MH_OK &&
				MH_EnableHook((LPVOID)pCDF) == MH_OK)
			{
				MELog(L"[DXGI] Early hook CreateDXGIFactory at %p (tearing=%d)", pCDF, (int)gFactoryTearingSupported.load());
			}
		}
		if (pCDF1)
		{
			if (MH_CreateHook((LPVOID)pCDF1, (LPVOID)&hkCreateDXGIFactory1, reinterpret_cast<LPVOID*>(&fpOriginalCreateDXGIFactory1)) == MH_OK &&
				MH_EnableHook((LPVOID)pCDF1) == MH_OK)
			{
				MELog(L"[DXGI] Early hook CreateDXGIFactory1 at %p", pCDF1);
			}
		}
	}
	if (hD3D11)
	{
		auto pD11Swap = (PFN_D3D11CreateDeviceAndSwapChain)GetProcAddress(hD3D11, "D3D11CreateDeviceAndSwapChain");
		if (pD11Swap && MH_CreateHook((LPVOID)pD11Swap, (LPVOID)&hkD3D11CreateDeviceAndSwapChain, reinterpret_cast<LPVOID*>(&fpOriginalD3D11CreateDeviceAndSwapChain)) == MH_OK &&
			MH_EnableHook((LPVOID)pD11Swap) == MH_OK)
		{
			MELog(L"[DXGI] Early hook D3D11CreateDeviceAndSwapChain at %p", pD11Swap);
		}
	}
}

static HRESULT STDMETHODCALLTYPE hkCreateSwapChain(
	IDXGIFactory* pFactory, IUnknown* pDevice, DXGI_SWAP_CHAIN_DESC* pDesc, IDXGISwapChain** ppSwapChain)
{
	if (!IsDummyDxgiThread() && pDesc)
	{
		MELog(L"[DXGI] CreateSwapChain req: %ux%u Fmt=%u Windowed=%d Buffers=%u SwapEffect=%u Sample=(%u,%u) Flags=0x%X",
			pDesc->BufferDesc.Width, pDesc->BufferDesc.Height, (unsigned)pDesc->BufferDesc.Format,
			(int)pDesc->Windowed, pDesc->BufferCount, (unsigned)pDesc->SwapEffect,
			pDesc->SampleDesc.Count, pDesc->SampleDesc.Quality, pDesc->Flags);
	}
	if (!IsDummyDxgiThread() && pDesc)
	{
		FsrTargetGeom fsrG;
		if (PrepareFsrSwapChainGeom(pDesc->OutputWindow, pDesc->BufferDesc.Width, pDesc->BufferDesc.Height, pDesc->SampleDesc.Count, fsrG))
		{
			DXGI_SWAP_CHAIN_DESC modDesc = *pDesc;
			modDesc.BufferDesc.Width = fsrG.physW;
			modDesc.BufferDesc.Height = fsrG.physH;
			modDesc.Windowed = TRUE;
			if (!gUseFlipModel)
			{
				modDesc.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
				modDesc.Flags &= ~DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
			}
			HRESULT hr = fpOriginalCreateSwapChain(pFactory, pDevice, &modDesc, ppSwapChain);
			if (SUCCEEDED(hr) && ppSwapChain && *ppSwapChain)
			{
				FinalizeFsrSwapChain(*ppSwapChain, pDevice, fsrG, modDesc.BufferDesc.Format);
				gDeviceLatencyConfigured.store(false);
				return hr;
			}
		}
	}
	if (IsDummyDxgiThread() || !gUseFlipModel || !pDesc || !CanUpgradeToFlipModel(pDesc))
	{
		return fpOriginalCreateSwapChain(pFactory, pDevice, pDesc, ppSwapChain);
	}

	DXGI_SWAP_CHAIN_DESC modDesc = *pDesc;
	if (modDesc.BufferCount < 2)
		modDesc.BufferCount = 2;
	modDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;

	if (gFactoryTearingSupported.load())
		modDesc.Flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;

	HRESULT hr = fpOriginalCreateSwapChain(pFactory, pDevice, &modDesc, ppSwapChain);
	if (SUCCEEDED(hr) && ppSwapChain && *ppSwapChain)
	{
		MELog(L"[DXGI] Upgraded SwapChain to FLIP_DISCARD (Buffers=%u, Flags=0x%X)", modDesc.BufferCount, modDesc.Flags);
		gDeviceLatencyConfigured.store(false);
		return hr;
	}

	MELog(L"[DXGI] Flip-Model CreateSwapChain failed (hr=0x%08X); falling back to original SwapChain desc", (unsigned)hr);
	return fpOriginalCreateSwapChain(pFactory, pDevice, pDesc, ppSwapChain);
}

static HRESULT STDMETHODCALLTYPE hkResizeBuffers(
	IDXGISwapChain* pSwapChain, UINT BufferCount, UINT Width, UINT Height, DXGI_FORMAT NewFormat, UINT SwapChainFlags)
{
	if (pSwapChain == gMainSwapChain && gUpscalerActive.load(std::memory_order_acquire))
	{
		std::lock_guard<std::mutex> lk(gFsrMutex);
		gUpscaler.ReleaseBackBufferRTV();
		UINT newRW = gUpscaler.renderW;
		UINT newRH = gUpscaler.renderH;
		// Track explicit sub-native resolution changes while ignoring native auto-size (0x0 or outW x outH)
		if (Width >= 320 && Height >= 200 &&
			(Width != gUpscaler.outW || Height != gUpscaler.outH) &&
			Width <= gUpscaler.outW && Height <= gUpscaler.outH)
		{
			newRW = Width;
			newRH = Height;
		}
		UINT adjFlags = gUseFlipModel ? SwapChainFlags : (SwapChainFlags & ~DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING);
		HRESULT hr = fpOriginalResizeBuffers(pSwapChain, BufferCount, gUpscaler.outW, gUpscaler.outH, NewFormat, adjFlags);
		if (SUCCEEDED(hr))
		{
			DXGI_FORMAT useFmt = (NewFormat != DXGI_FORMAT_UNKNOWN) ? NewFormat : gUpscaler.fmt;
			bool ensured = false;
			{
				ScopedInternalFsr _fsrScope;
				ensured = gUpscaler.EnsureSizeResources(newRW, newRH, gUpscaler.outW, gUpscaler.outH, useFmt, pSwapChain, fpOriginalGetBuffer);
			}
			if (ensured)
			{
				gAtomicRenderW.store(gUpscaler.renderW, std::memory_order_release);
				gAtomicRenderH.store(gUpscaler.renderH, std::memory_order_release);
			}
			UpdateSwapChainState(pSwapChain);
		}
		return hr;
	}

	UINT adjCount = BufferCount;
	UINT adjFlags = SwapChainFlags;
	if (gActiveSwapIsFlip.load() && adjCount > 0 && adjCount < 2)
		adjCount = 2;
	if (gActiveSwapHasTearing.load())
		adjFlags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;

	HRESULT hr = fpOriginalResizeBuffers(pSwapChain, adjCount, Width, Height, NewFormat, adjFlags);
	if (FAILED(hr) && (adjFlags != SwapChainFlags || adjCount != BufferCount))
		hr = fpOriginalResizeBuffers(pSwapChain, BufferCount, Width, Height, NewFormat, SwapChainFlags);

	if (SUCCEEDED(hr))
		UpdateSwapChainState(pSwapChain);
	return hr;
}

static void ProcessUpscalerHotkeysLocked(DWORD nowTick)
{
	if (gUpscalerCfg.hotkeys && gGameWnd && GetForegroundWindow() == gGameWnd && (GetAsyncKeyState(VK_CONTROL) & 0x8000))
	{
		static const int kHotVks[4] = { VK_F8, VK_F9, VK_F10, VK_F11 };
		static const int kSharpCycle[4] = { 15, 25, 35, 45 };
		bool changed = false;
		for (int i = 0; i < 4; i++)
		{
			bool down = (GetAsyncKeyState(kHotVks[i]) & 0x8000) != 0;
			bool edge = down && !gPrevHotkeyState[i];
			gPrevHotkeyState[i] = down;
			if (!edge) continue;
			changed = true;
			if (i == 0)
				gUpscalerCfg.edgeAA = (gUpscalerCfg.edgeAA + 1) % 3;
			else if (i == 1)
				gUpscalerCfg.mode = (UpscaleMode)(((int)gUpscalerCfg.mode + 1) % 3);
			else if (i == 2)
			{
				int nextSharp = kSharpCycle[0];
				for (int s = 0; s < 4; s++)
				{
					if (gUpscalerCfg.sharpnessPct < kSharpCycle[s])
					{
						nextSharp = kSharpCycle[s];
						break;
					}
				}
				gUpscalerCfg.sharpnessPct = nextSharp;
			}
			else if (i == 3)
				gUpscalerCfg.aspectMode = (AspectMode)(((int)gUpscalerCfg.aspectMode + 1) % 3);
		}
		if (changed)
		{
			{
				ScopedInternalFsr _fsrScope;
				gUpscaler.ApplyLiveConfig(gUpscalerCfg);
			}
			gUpscalerConfigDirty.store(true);
			gLastHotkeySaveTick = nowTick;
			MELog(L"[Upscaler] Hotkey update: mode=%ls aspect=%ls sharp=%d%% edgeAA=%d",
				UpscaleModeName(gUpscalerCfg.mode), AspectModeName(gUpscalerCfg.aspectMode),
				gUpscalerCfg.sharpnessPct, gUpscalerCfg.edgeAA);
		}
	}
	if (gUpscalerConfigDirty.load() && (nowTick - gLastHotkeySaveTick) >= 750)
	{
		if (gUpscalerConfigDirty.exchange(false))
			SaveUpscalerConfig(gUpscalerCfg);
	}
}

static HRESULT PresentCommon(IDXGISwapChain* pSwapChain, UINT SyncInterval, UINT Flags, bool isPresent1, const DXGI_PRESENT_PARAMETERS* pParams)
{
	if (!gDeviceLatencyConfigured.exchange(true) && pSwapChain)
	{
		ID3D11Device* pD3dDev = nullptr;
		if (SUCCEEDED(pSwapChain->GetDevice(__uuidof(ID3D11Device), (void**)&pD3dDev)) && pD3dDev)
		{
			HookD3D11ContextViewSetters(pD3dDev);
			pD3dDev->Release();
		}
		IDXGIDevice1* pDxgiDev1 = nullptr;
		if (SUCCEEDED(pSwapChain->GetDevice(__uuidof(IDXGIDevice1), (void**)&pDxgiDev1)) && pDxgiDev1)
		{
			HRESULT hrLat = pDxgiDev1->SetMaximumFrameLatency(1);
			pDxgiDev1->Release();
			MELog(L"[DXGI] SetMaximumFrameLatency(1) hr=0x%08X", (unsigned)hrLat);
		}
		UpdateSwapChainState(pSwapChain);
	}

	LARGE_INTEGER entryQpc;
	QueryPerformanceCounter(&entryQpc);
	double upscaleMs = 0.0;
	double hotkeyIoMs = 0.0;
	bool isTestPresent = (Flags & DXGI_PRESENT_TEST) != 0;
	bool isMinimized = (gGameWnd && IsIconic(gGameWnd) != FALSE);
	if (!isTestPresent && !isMinimized && pSwapChain == gMainSwapChain && gUpscalerActive.load(std::memory_order_acquire))
	{
		if (!gFsrBorderlessReasserted.exchange(true) && gGameWnd && gFsrWinW > 0)
		{
			RECT rw = {};
			if (GetWindowRect(gGameWnd, &rw) && ((rw.right - rw.left) != (LONG)gFsrWinW || (rw.bottom - rw.top) != (LONG)gFsrWinH))
			{
				EnsureGameBorderlessStyle(gGameWnd);
				if (fpOriginalSetWindowPos)
					fpOriginalSetWindowPos(gGameWnd, HWND_TOP, gFsrMonL, gFsrMonT, (int)gFsrWinW, (int)gFsrWinH, SWP_FRAMECHANGED | SWP_SHOWWINDOW);
			}
		}
		DWORD tickNow = GetTickCount();
		std::lock_guard<std::mutex> lk(gFsrMutex);
		// Time hotkey/INI I/O separately so upscale_ms measures strictly D3D11 upscaler submission
		LARGE_INTEGER hk0, hk1, u0, u1;
		QueryPerformanceCounter(&hk0);
		ProcessUpscalerHotkeysLocked(tickNow);
		QueryPerformanceCounter(&hk1);
		if (gQpcFreq.QuadPart > 0)
			hotkeyIoMs = (double)(hk1.QuadPart - hk0.QuadPart) * 1000.0 / (double)gQpcFreq.QuadPart;

		QueryPerformanceCounter(&u0);
		ID3D11Device* pCurDev = nullptr;
		if (SUCCEEDED(pSwapChain->GetDevice(__uuidof(ID3D11Device), (void**)&pCurDev)) && pCurDev)
		{
			{
				ScopedInternalFsr _fsrScope;
				if (gUpscaler.EnsureDeviceAndShaders(pCurDev) &&
					(gUpscaler.resourcesReady || gUpscaler.EnsureSizeResources(gUpscaler.renderW, gUpscaler.renderH, gUpscaler.outW, gUpscaler.outH, gUpscaler.fmt, pSwapChain, fpOriginalGetBuffer)))
				{
					gUpscaler.RenderUpscale(pSwapChain, fpOriginalGetBuffer);
				}
			}
			pCurDev->Release();
		}
		QueryPerformanceCounter(&u1);
		if (gQpcFreq.QuadPart > 0)
			upscaleMs = (double)(u1.QuadPart - u0.QuadPart) * 1000.0 / (double)gQpcFreq.QuadPart;
	}

	LARGE_INTEGER now;
	QueryPerformanceCounter(&now);
	double waitMs = 0.0;

	// Optional VSync cliff bypass + precise 60.0 FPS pacing
	UINT useSync = SyncInterval;
	if (gForceNoVSyncCliff && SyncInterval > 0)
		useSync = 0;

	if (!isTestPresent && gForceNoVSyncCliff && gTargetFps > 1.0 && gQpcFreq.QuadPart > 0)
	{
		LONGLONG intervalTicks = (LONGLONG)((double)gQpcFreq.QuadPart / gTargetFps);
		if (gNextTargetQpc.QuadPart == 0)
		{
			gNextTargetQpc.QuadPart = now.QuadPart + intervalTicks;
		}
		else
		{
			LONGLONG remain = gNextTargetQpc.QuadPart - now.QuadPart;
			if (remain < -2 * intervalTicks)
			{
				gNextTargetQpc.QuadPart = now.QuadPart;
			}
			else if (remain > 0)
			{
				double remainMs = (double)remain * 1000.0 / (double)gQpcFreq.QuadPart;
				if (remainMs > 1.2)
				{
					if (gWaitTimer)
					{
						LONGLONG wait100ns = -(LONGLONG)((remainMs - 0.40) * 10000.0);
						LARGE_INTEGER liDue;
						liDue.QuadPart = wait100ns;
						if (wait100ns < -5000 && SetWaitableTimer(gWaitTimer, &liDue, 0, NULL, NULL, FALSE))
							WaitForSingleObject(gWaitTimer, 25);
					}
					else if (remainMs > 3.5)
					{
						Sleep((DWORD)(remainMs - 2.8));
					}
				}
				for (;;)
				{
					LARGE_INTEGER cur;
					QueryPerformanceCounter(&cur);
					if (cur.QuadPart >= gNextTargetQpc.QuadPart)
						break;
					_mm_pause();
				}
			}
			LARGE_INTEGER after;
			QueryPerformanceCounter(&after);
			waitMs = (double)(after.QuadPart - now.QuadPart) * 1000.0 / (double)gQpcFreq.QuadPart;
			gNextTargetQpc.QuadPart += intervalTicks;
			if (gNextTargetQpc.QuadPart < after.QuadPart)
				gNextTargetQpc.QuadPart = after.QuadPart + intervalTicks;
		}
	}

	UINT useFlags = Flags;
	if (!isTestPresent && gForceNoVSyncCliff && useSync == 0 && gFlipTearingEligible.load())
	{
		BOOL isFullscreen = FALSE;
		if (SUCCEEDED(pSwapChain->GetFullscreenState(&isFullscreen, nullptr)) && !isFullscreen)
			useFlags |= DXGI_PRESENT_ALLOW_TEARING;
	}

	auto callOrig = [&](UINT f) -> HRESULT {
		if (isPresent1 && fpOriginalPresent1)
			return fpOriginalPresent1(static_cast<IDXGISwapChain1*>(pSwapChain), useSync, f, pParams);
		return fpOriginalPresent(pSwapChain, useSync, f);
	};

	LARGE_INTEGER p0, endNow;
	QueryPerformanceCounter(&p0);
	HRESULT hr = callOrig(useFlags);
	if (hr == DXGI_ERROR_INVALID_CALL && useFlags != Flags)
	{
		gFlipTearingEligible.store(false);
		MELog(L"[DXGI] Present ALLOW_TEARING returned INVALID_CALL; disabling tearing flag cleanly.");
		hr = callOrig(Flags);
	}

	if (!isTestPresent)
	{
		QueryPerformanceCounter(&endNow);
		double presentCallMs = gQpcFreq.QuadPart > 0 ? ((double)(endNow.QuadPart - p0.QuadPart) * 1000.0 / (double)gQpcFreq.QuadPart) : 0.0;
		if (gLastPresentQpc.QuadPart != 0 && gQpcFreq.QuadPart > 0)
		{
			double dtMs = (double)(endNow.QuadPart - gLastPresentQpc.QuadPart) * 1000.0 / (double)gQpcFreq.QuadPart;
			double workMs = (double)(entryQpc.QuadPart - gLastPresentQpc.QuadPart) * 1000.0 / (double)gQpcFreq.QuadPart;
			if (workMs < 0.0) workMs = 0.0;
			// Capture long freezes (>= 1000 ms, including > 5000 ms); only reject non-finite or non-positive deltas
			if (gLogTelemetry && std::isfinite(dtMs) && dtMs > 0.0)
			{
				double otherMs = TelemetryV2::ComputeOtherOverheadMs(dtMs, workMs, upscaleMs, waitMs, presentCallMs);
				double qpcRelS = gTelemAnchor.ObserveNow(nullptr);
				std::lock_guard<std::mutex> lk(gStatsMutex);
				uint64_t fSeq = 0;
				gFrameSeq.Next(fSeq);

				TelemetryV2::FrameRecord rec = {};
				rec.frameSeq = fSeq;
				rec.qpcRelS = qpcRelS;
				rec.dtMs = dtMs;
				rec.workMs = workMs;
				rec.upscaleMs = upscaleMs;
				rec.paceWaitMs = waitMs;
				rec.presentMs = presentCallMs;
				rec.otherOverheadMs = otherMs;
				rec.hotkeyIoMs = hotkeyIoMs;
				gFrameRing.Push(rec);

				if (gHitchFile != INVALID_HANDLE_VALUE && qpcRelS >= 15.0 && dtMs > 22.0)
				{
					if (gHitchLoggedCount < TelemetryV2::kDefaultMaxHitches)
					{
						int freezeFlag = (dtMs >= TelemetryV2::kFreezeThresholdMs) ? 1 : 0;
						int setSan = gSanitizedCount.load();
						int ctxBlk = gCtxSanitizedCount.load();
						int vehL1  = gVehRecoveredCount.load();
						int vehL2  = gD3D11VehCount.load();
						int upMode = gUpscalerActive.load(std::memory_order_acquire) ? (int)gUpscalerCfg.mode : -1;
						char hline[352];
						int hl = _snprintf(hline, sizeof(hline) - 1,
							"%s,%s,%llu,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%d,%d,%d,%d,%d,%d\r\n",
							gDaemonSessionId.c_str(), gLaunchId.c_str(), (unsigned long long)fSeq, qpcRelS,
							dtMs, workMs, upscaleMs, waitMs, presentCallMs, otherMs,
							freezeFlag, setSan, ctxBlk, vehL1, vehL2, upMode);
						if (hl > 0)
						{
							DWORD w = 0;
							WriteFile(gHitchFile, hline, (DWORD)hl, &w, nullptr);
							gHitchLoggedCount++;
						}
					}
					else
					{
						gHitchDroppedCount++;
					}
				}

				if ((qpcRelS - gLastFlushQpcS) >= 2.0)
				{
					FlushStatsLocked(qpcRelS);
					gLastFlushQpcS = qpcRelS;
				}
			}
		}
		gLastPresentQpc = endNow;
	}
	return hr;
}

static HRESULT STDMETHODCALLTYPE hkPresent(IDXGISwapChain* pSwapChain, UINT SyncInterval, UINT Flags)
{
	return PresentCommon(pSwapChain, SyncInterval, Flags, false, nullptr);
}

static HRESULT STDMETHODCALLTYPE hkPresent1(
	IDXGISwapChain1* pSwapChain, UINT SyncInterval, UINT PresentFlags, const DXGI_PRESENT_PARAMETERS* pPresentParameters)
{
	return PresentCommon(pSwapChain, SyncInterval, PresentFlags, true, pPresentParameters);
}

void ApplyStutterFix(bool enabled)
{
	if (!enabled)
		return;

	static const unsigned char aob[37] = {
		0x48, 0x88, 0x88, 0x88, 0x80, 0xB9, 0x88, 0x88, 0x00, 0x00, 0x00,
		0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88,
		0x88, 0x88, 0x88, 0x88, 0x88, 0x00, 0x00, 0x88, 0x8B, 0x88, 0x88,
		0x44, 0x24, 0x20, 0x01
	};
	static const unsigned char mask[37] = {
		0, 1, 1, 1, 0, 0, 1, 1, 0, 0, 0,
		1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
		1, 1, 1, 1, 1, 0, 0, 1, 0, 1, 1,
		0, 0, 0, 0
	};
	static const unsigned char patch[7] = { 0x48, 0x85, 0xC9, 0x90, 0x90, 0x90, 0x90 };

	void* addr = AOBScanner::GetSingleton()->ScanMasked(aob, mask, 37);
	if (!addr)
	{
		MELog(L"[StutterFix] EnumDevices stutter AOB not found (skipping safely).");
		return;
	}

	unsigned char* patchAddr = (unsigned char*)addr + 4;
	DWORD oldProt = 0;
	if (VirtualProtect(patchAddr, sizeof(patch), PAGE_EXECUTE_READWRITE, &oldProt))
	{
		memcpy(patchAddr, patch, sizeof(patch));
		VirtualProtect(patchAddr, sizeof(patch), oldProt, &oldProt);
		MELog(L"[StutterFix] Patched WM_DEVICECHANGE/EnumDevices micro-stutter at %p", patchAddr);
	}
}

void ApplyNoLogoPatch(bool enabled)
{
	if (!enabled)
		return;

	static unsigned short aob[30] = {
		0x74, 0x30, 0x48, 0x8d, 0x54, 0x24, 0x30, 0x48, 0x8b, 0xcd,
		0xe8, 0x100, 0x100, 0x100, 0x100, 0x90, 0xbb, 0x01, 0x00, 0x00,
		0x00, 0x89, 0x5c, 0x24, 0x20, 0x44, 0x0f, 0xb6, 0x4e, 0x04
	};
	void* addr = AOBScanner::GetSingleton()->Scan(aob, 30);
	if (!addr)
	{
		MELog(L"[ModEngine] NoLogo AOB not found (skipping safely).");
		return;
	}
	DWORD oldProt = 0;
	if (VirtualProtect(addr, 1, PAGE_EXECUTE_READWRITE, &oldProt))
	{
		*(unsigned char*)addr = 0x75;
		VirtualProtect(addr, 1, oldProt, &oldProt);
		MELog(L"[ModEngine] Applied SkipLogos patch at %p", addr);
	}
}

typedef BOOL (WINAPI *PFN_GetSystemCpuSetInformation)(PSYSTEM_CPU_SET_INFORMATION, ULONG, PULONG, HANDLE, ULONG);
typedef BOOL (WINAPI *PFN_SetProcessDefaultCpuSets)(HANDLE, const ULONG*, ULONG);

void ApplyProcessTuning(bool highPriority, bool pinHybridCpuSets)
{
	if (highPriority)
	{
		if (SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS))
			MELog(L"[Perf] Set process priority to HIGH_PRIORITY_CLASS");
	}
	if (!pinHybridCpuSets)
		return;

	HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
	if (!k32) return;
	auto fnGet = (PFN_GetSystemCpuSetInformation)GetProcAddress(k32, "GetSystemCpuSetInformation");
	auto fnSet = (PFN_SetProcessDefaultCpuSets)GetProcAddress(k32, "SetProcessDefaultCpuSets");
	if (!fnGet || !fnSet)
	{
		MELog(L"[Perf] CPU-Set API unavailable on this Windows build (skipping safely).");
		return;
	}

	SYSTEM_CPU_SET_INFORMATION buf[64] = {};
	ULONG retLen = 0;
	if (!fnGet(buf, sizeof(buf), &retLen, GetCurrentProcess(), 0) || retLen == 0)
	{
		MELog(L"[Perf] GetSystemCpuSetInformation returned 0 bytes (skipping safely).");
		return;
	}

	ULONG sel[64] = {};
	ULONG selCnt = 0;
	int pCount = 0;
	int eCount = 0;
	int totalCount = 0;
	for (ULONG off = 0; off < retLen;)
	{
		const auto* info = (const SYSTEM_CPU_SET_INFORMATION*)((const BYTE*)buf + off);
		if (info->Size == 0) break;
		if (info->Type == 0)
		{
			totalCount++;
			if (info->CpuSet.EfficiencyClass >= 1 && selCnt < 64)
			{
				sel[selCnt++] = info->CpuSet.Id;
				pCount++;
			}
			else if (info->CpuSet.EfficiencyClass == 0 && eCount < 2 && selCnt < 64)
			{
				sel[selCnt++] = info->CpuSet.Id;
				eCount++;
			}
		}
		off += info->Size;
	}

	// Only restrict on genuinely hybrid topologies where keeping 2 E-cores leaves extra E-cores parked
	if (pCount > 0 && selCnt > 0 && (int)selCnt < totalCount)
	{
		if (fnSet(GetCurrentProcess(), sel, selCnt))
		{
			MELog(L"[Perf] Pinned default CPU-Sets: %lu/%d logical CPUs (%d P-core threads + %d E-cores; remaining E-cores parked)",
				selCnt, totalCount, pCount, eCount);
		}
		else
		{
			MELog(L"[Perf] SetProcessDefaultCpuSets failed (err=%lu)", GetLastError());
		}
	}
}

typedef HRESULT (WINAPI *PFN_D3D11CreateDeviceAndSwapChain)(
	IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT,
	const D3D_FEATURE_LEVEL*, UINT, UINT, const DXGI_SWAP_CHAIN_DESC*,
	IDXGISwapChain**, ID3D11Device**, D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);

typedef HRESULT (WINAPI *PFN_CreateDXGIFactory1)(REFIID, void**);

void HookDXGIPresentAsync(bool forceNoVSyncCliff, double targetFps, bool logTelemetry, bool useFlipModel)
{
	gForceNoVSyncCliff = forceNoVSyncCliff;
	gTargetFps = targetFps;
	gLogTelemetry = logTelemetry;
	gUseFlipModel = useFlipModel;

	if (!forceNoVSyncCliff && !logTelemetry && !useFlipModel && gUpscalerCfg.mode == UpscaleMode::Off)
		return;

	QueryPerformanceFrequency(&gQpcFreq);
	gLastFlushQpcS = 0.0;
	if (gForceNoVSyncCliff)
	{
		timeBeginPeriod(1);
		gTimerPeriodSet = true;
		gWaitTimer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
		MELog(L"[DXGI] High-res WaitableTimer %ls", gWaitTimer ? L"enabled" : L"unavailable (Sleep fallback)");
	}
	if (gLogTelemetry)
		OpenPerfLog();

	// Wait for game to load d3d11.dll & dxgi.dll
	HMODULE hD3D11 = NULL;
	HMODULE hDXGI = NULL;
	for (int i = 0; i < 60; i++)
	{
		hD3D11 = GetModuleHandleW(L"d3d11.dll");
		hDXGI = GetModuleHandleW(L"dxgi.dll");
		if (hD3D11 && hDXGI) break;
		Sleep(250);
	}
	if (!hD3D11 || !hDXGI)
	{
		MELog(L"[DXGI] d3d11/dxgi not loaded in time, skipping Present hook.");
		return;
	}

	auto fnD3D11Create = (PFN_D3D11CreateDeviceAndSwapChain)GetProcAddress(hD3D11, "D3D11CreateDeviceAndSwapChain");
	auto fnCreateFactory1 = (PFN_CreateDXGIFactory1)GetProcAddress(hDXGI, "CreateDXGIFactory1");
	if (!fnD3D11Create)
	{
		MELog(L"[DXGI] D3D11CreateDeviceAndSwapChain not found.");
		return;
	}

	gDummyDxgiThreadId.store(GetCurrentThreadId());

	// Check active GPU adapters & tearing capability via DXGI
	IDXGIAdapter1* pPreferredAdapter = nullptr;
	if (fnCreateFactory1)
	{
		IDXGIFactory1* pFactory = nullptr;
		if (SUCCEEDED(fnCreateFactory1(__uuidof(IDXGIFactory1), (void**)&pFactory)) && pFactory)
		{
			IDXGIFactory5* pFactory5 = nullptr;
			if (SUCCEEDED(pFactory->QueryInterface(AGY_IID_IDXGIFactory5, (void**)&pFactory5)) && pFactory5)
			{
				BOOL allowTearing = FALSE;
				if (SUCCEEDED(pFactory5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allowTearing, sizeof(allowTearing))))
					gFactoryTearingSupported.store(allowTearing != FALSE);
				pFactory5->Release();
			}
			MELog(L"[DXGI] ALLOW_TEARING supported=%d", (int)gFactoryTearingSupported.load());

			IDXGIAdapter1* pAdapter = nullptr;
			for (UINT idx = 0; pFactory->EnumAdapters1(idx, &pAdapter) != DXGI_ERROR_NOT_FOUND; idx++)
			{
				DXGI_ADAPTER_DESC1 desc = {};
				if (SUCCEEDED(pAdapter->GetDesc1(&desc)))
				{
					MELog(L"[DXGI] Adapter[%u]: %ls (Vendor=0x%04X, VRAM=%llu MB)",
						idx, desc.Description, desc.VendorId, (unsigned long long)(desc.DedicatedVideoMemory / (1024 * 1024)));
					if (desc.VendorId == 0x10DE && !pPreferredAdapter)
					{
						pPreferredAdapter = pAdapter;
						continue;
					}
				}
				pAdapter->Release();
			}
			pFactory->Release();
		}
	}

	HWND dummyWnd = CreateWindowExW(0, L"STATIC", L"DummyDXGI", WS_POPUP,
		0, 0, 1, 1, NULL, NULL, GetModuleHandleW(NULL), NULL);
	if (!dummyWnd)
	{
		gDummyDxgiThreadId.store(0);
		if (pPreferredAdapter) pPreferredAdapter->Release();
		MELog(L"[DXGI] Failed to create dummy HWND.");
		return;
	}

	DXGI_SWAP_CHAIN_DESC scd = {};
	scd.BufferCount = 2;
	scd.BufferDesc.Width = 1;
	scd.BufferDesc.Height = 1;
	scd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
	scd.OutputWindow = dummyWnd;
	scd.SampleDesc.Count = 1;
	scd.Windowed = TRUE;
	scd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

	IDXGISwapChain* pSwapChain = nullptr;
	ID3D11Device* pDevice = nullptr;
	ID3D11DeviceContext* pCtx = nullptr;
	D3D_FEATURE_LEVEL fl;

	HRESULT hr = fnD3D11Create(
		pPreferredAdapter ? (IDXGIAdapter*)pPreferredAdapter : nullptr,
		pPreferredAdapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE,
		NULL, 0, NULL, 0, D3D11_SDK_VERSION, &scd, &pSwapChain, &pDevice, &fl, &pCtx);
	gDummyDxgiThreadId.store(0);

	if (pPreferredAdapter) pPreferredAdapter->Release();

	if (FAILED(hr) || !pSwapChain)
	{
		DestroyWindow(dummyWnd);
		MELog(L"[DXGI] Dummy D3D11CreateDeviceAndSwapChain failed: 0x%08X", (unsigned)hr);
		return;
	}

	void** scVtbl = *(void***)pSwapChain;
	void* pPresentAddr = scVtbl[8];
	void* pResizeAddr = scVtbl[13];

	IDXGIFactory* pParentFactory = nullptr;
	if (SUCCEEDED(pSwapChain->GetParent(AGY_IID_IDXGIFactory, (void**)&pParentFactory)) && pParentFactory)
	{
		if (gUseFlipModel || gUpscalerCfg.mode != UpscaleMode::Off)
			HookFactoryInstance(pParentFactory, L"DummyParent");
		pParentFactory->Release();
	}

	IDXGISwapChain1* pDummySc1 = nullptr;
	void* pPresent1Addr = nullptr;
	if (SUCCEEDED(pSwapChain->QueryInterface(AGY_IID_IDXGISwapChain1, (void**)&pDummySc1)) && pDummySc1)
	{
		void** vt1 = *(void***)pDummySc1;
		pPresent1Addr = vt1[22];
		pDummySc1->Release();
	}

	pSwapChain->Release();
	if (pCtx) pCtx->Release();
	if (pDevice) pDevice->Release();
	DestroyWindow(dummyWnd);

	if ((gUseFlipModel || gUpscalerCfg.mode != UpscaleMode::Off) && pResizeAddr)
	{
		TryHookUnique(pResizeAddr, (LPVOID)&hkResizeBuffers, (LPVOID*)&fpOriginalResizeBuffers, L"IDXGISwapChain::ResizeBuffers");
	}
	if (pPresent1Addr)
	{
		TryHookUnique(pPresent1Addr, (LPVOID)&hkPresent1, (LPVOID*)&fpOriginalPresent1, L"IDXGISwapChain1::Present1");
	}

	if (!gPresentHooked.load() && TryHookUnique(pPresentAddr, (LPVOID)&hkPresent, (LPVOID*)&fpOriginalPresent, L"IDXGISwapChain::Present"))
	{
		gPresentHooked.store(true);
		MELog(L"[DXGI] Hooked IDXGISwapChain::Present at %p (forceNoVSyncCliff=%d, targetFps=%.1f, telemetry=%d, flipModel=%d, upscale=%ls)",
			pPresentAddr, (int)gForceNoVSyncCliff, gTargetFps, (int)gLogTelemetry, (int)gUseFlipModel, UpscaleModeName(gUpscalerCfg.mode));
	}
}

void ShutdownPerfHooks(bool processTerminating)
{
	gUpscalerActive.store(false);
	gUpscalerClientHookActive.store(false);
	if (gVehHandle)
	{
		RemoveVectoredExceptionHandler(gVehHandle);
		gVehHandle = nullptr;
	}
	if (gTimerPeriodSet)
	{
		timeEndPeriod(1);
		gTimerPeriodSet = false;
	}
	// Under DLL_PROCESS_DETACH with lpReserved != NULL (process terminating),
	// never acquire mutexes, release COM objects, or run INI file I/O under loader lock.
	if (processTerminating || IsCrashInProgress())
		return;

	if (gUpscalerConfigDirty.exchange(false))
		SaveUpscalerConfig(gUpscalerCfg);
	{
		std::lock_guard<std::mutex> lk(gFsrMutex);
		gUpscaler.Shutdown();
	}
	if (gWaitTimer)
	{
		CloseHandle(gWaitTimer);
		gWaitTimer = NULL;
	}
	std::lock_guard<std::mutex> lk(gStatsMutex);
	FlushStatsLocked(gTelemAnchor.ObserveNow(nullptr));
	if (gPerfFile != INVALID_HANDLE_VALUE)
	{
		FlushFileBuffers(gPerfFile);
		CloseHandle(gPerfFile);
		gPerfFile = INVALID_HANDLE_VALUE;
	}
	if (gHitchFile != INVALID_HANDLE_VALUE)
	{
		FlushFileBuffers(gHitchFile);
		CloseHandle(gHitchFile);
		gHitchFile = INVALID_HANDLE_VALUE;
	}
}
