#include "stdafx.h"
#include "dinput8/dinputWrapper.h"
#include "ModEngineLog.h"
#include "Game.h"
#include "ModLoader.h"
#include "AOBScanner.h"
#include "PerfHooks.h"
#include "MinHook/include/MinHook.h"

tDirectInput8Create oDirectInput8Create = NULL;

static std::atomic<bool> gHooksInstalled(false);
static std::atomic<bool> gHookFailed(false);

static void GetExeDirIniPath(wchar_t* out, size_t cap)
{
	DWORD n = GetModuleFileNameW(NULL, out, (DWORD)cap);
	if (n > 0 && n < cap)
	{
		wchar_t* slash = wcsrchr(out, L'\\');
		if (slash) slash[1] = L'\0';
		wcsncat(out, L"modengine.ini", cap - lstrlenW(out) - 1);
	}
	else
	{
		wcsncpy(out, L".\\modengine.ini", cap - 1);
	}
}

static void ApplyOverrideHooks(const wchar_t* iniPath)
{
	if (gHooksInstalled.load() || gHookFailed.load())
		return;

	if (GetGameType() == GAME_UNKNOWN)
	{
		MELog(L"[FATAL] Unknown executable, refusing to hook.");
		gHookFailed.store(true);
		return;
	}

	bool loadUXMFiles = (GetPrivateProfileIntW(L"files", L"loadUXMFiles", 0, iniPath) == 1);
	bool useModOverride = (GetPrivateProfileIntW(L"files", L"useModOverrideDirectory", 1, iniPath) == 1);
	bool cachePaths = (GetPrivateProfileIntW(L"files", L"cacheFilePaths", 1, iniPath) == 1);

	static wchar_t modDir[512] = { 0 };
	GetPrivateProfileStringW(L"files", L"modOverrideDirectory", L"\\mods", modDir, 500, iniPath);

	MELog(L"[ModEngine] Override directory setting: %ls", modDir);

	if (!HookModLoader(loadUXMFiles, useModOverride, cachePaths, modDir))
	{
		MELog(L"[FATAL] HookModLoader failed - archive AOB pattern not found.");
		gHookFailed.store(true);
		return;
	}

	gHooksInstalled.store(true);
	MELog(L"[ModEngine] Mod override hooks installed successfully.");
}

static DWORD WINAPI HookWorker(LPVOID)
{
	wchar_t iniPath[MAX_PATH] = { 0 };
	GetExeDirIniPath(iniPath, MAX_PATH);

	bool useFlipModel = (GetPrivateProfileIntW(L"perf", L"useFlipModel", 1, iniPath) == 1);
	InstallEarlyDXGIHooks(useFlipModel);

	for (int attempt = 1; attempt <= 10; attempt++)
	{
		MELog(L"[ModEngine] Hook attempt %d/10 ...", attempt);
		ApplyOverrideHooks(iniPath);
		if (gHooksInstalled.load() || gHookFailed.load())
			break;
		Sleep(1000);
	}

	bool skipLogos = (GetPrivateProfileIntW(L"misc", L"skipLogos", 1, iniPath) == 1);
	bool fixStutter = (GetPrivateProfileIntW(L"perf", L"fixDeviceStutter", 1, iniPath) == 1);
	bool highPriority = (GetPrivateProfileIntW(L"perf", L"highProcessPriority", 1, iniPath) == 1);
	bool pinCpuSets = (GetPrivateProfileIntW(L"perf", L"pinHybridCpuSets", 1, iniPath) == 1);
	bool noVSyncCliff = (GetPrivateProfileIntW(L"perf", L"forceNoVSyncCliff", 1, iniPath) == 1);
	int targetFps = (int)GetPrivateProfileIntW(L"perf", L"targetFps", 60, iniPath);
	bool logTelemetry = (GetPrivateProfileIntW(L"perf", L"logPerfTelemetry", 1, iniPath) == 1);

	ApplyNoLogoPatch(skipLogos);
	ApplyProcessTuning(highPriority, pinCpuSets);
	ApplyD3D11NullViewCrashFix();

	// Install DXGI SwapChain/Present hooks immediately before the game creates its main SwapChain
	HookDXGIPresentAsync(noVSyncCliff, (double)targetFps, logTelemetry, useFlipModel);

	// Give Steam/RUNE & DInput8 init a moment before patching EnumDevices
	Sleep(1500);
	ApplyStutterFix(fixStutter);
	return 0;
}

static LONG WINAPI CrashFilter(EXCEPTION_POINTERS* ep)
{
	LogCrashForensics(ep);
	return EXCEPTION_CONTINUE_SEARCH;
}

static BOOL InitInstance(HMODULE)
{
	wchar_t iniPath[MAX_PATH] = { 0 };
	GetExeDirIniPath(iniPath, MAX_PATH);

	// Optional chainloaded dinput8 DLL
	wchar_t chainPath[MAX_PATH] = { 0 };
	GetPrivateProfileStringW(L"misc", L"chainDInput8DLLPath", L"", chainPath, MAX_PATH, iniPath);
	HMODULE hMod = NULL;
	if (chainPath[0] != L'\0')
	{
		wchar_t fullChain[MAX_PATH] = { 0 };
		DWORD n = GetModuleFileNameW(NULL, fullChain, MAX_PATH);
		if (n > 0 && n < MAX_PATH)
		{
			wchar_t* slash = wcsrchr(fullChain, L'\\');
			if (slash) *slash = L'\0';
			wcsncat(fullChain, chainPath, MAX_PATH - lstrlenW(fullChain) - 1);
			hMod = LoadLibraryW(fullChain);
			if (hMod)
				MELog(L"[ModEngine] Chainloaded %ls", fullChain);
			else
				MELog(L"[ModEngine] WARNING: failed to chainload %ls", fullChain);
		}
	}

	if (!hMod)
	{
		wchar_t dllPath[MAX_PATH] = { 0 };
		GetSystemDirectoryW(dllPath, MAX_PATH);
		lstrcatW(dllPath, L"\\dinput8.dll");
		hMod = LoadLibraryW(dllPath);
		if (!hMod)
		{
			MELog(L"[ModEngine] FATAL: could not load system dinput8.dll");
			return FALSE;
		}
		MELog(L"[ModEngine] Proxied system dinput8.dll OK");
	}

	oDirectInput8Create = (tDirectInput8Create)GetProcAddress(hMod, "DirectInput8Create");
	if (oDirectInput8Create == NULL)
	{
		MELog(L"[ModEngine] FATAL: dinput8.dll has no DirectInput8Create");
		return FALSE;
	}

	if (MH_Initialize() != MH_OK)
	{
		MELog(L"[ModEngine] FATAL: MinHook failed to initialize");
		return FALSE;
	}
	MELog(L"[ModEngine] MinHook initialized");

	UpscalerConfig upCfg;
	LoadUpscalerConfig(iniPath, upCfg);
	ConfigureUpscaler(upCfg);
	if (GetGameType() == GAME_SEKIRO)
		ApplyCustomWindowedResPatch();
	return TRUE;
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID lpReserved)
{
	if (reason == DLL_PROCESS_ATTACH)
	{
		DisableThreadLibraryCalls(hModule);
		MELogInit();
		SetUnhandledExceptionFilter(CrashFilter);
		MELog(L"================ Sekiro 60FPS ModEngine (1.6) ================");

		wchar_t exePathW[MAX_PATH] = { 0 };
		DWORD n = GetModuleFileNameW(NULL, exePathW, MAX_PATH);
		if (n)
		{
			FILE* f = _wfopen(exePathW, L"rb");
			if (f)
			{
				fseek(f, 0, SEEK_END);
				long sz = ftell(f);
				fclose(f);
				MELog(L"[ModEngine] Executable: %ls (%ld bytes)", exePathW, sz);
			}
		}

		if (InitInstance(hModule))
			CreateThread(NULL, 0, HookWorker, NULL, 0, NULL);
		else
			MELog(L"[ModEngine] FATAL: init failed.");
	}
	else if (reason == DLL_PROCESS_DETACH)
	{
		const bool processTerminating = (lpReserved != nullptr);
		ShutdownPerfHooks(processTerminating);
		if (!processTerminating && !IsCrashInProgress())
		{
			MELog(L"[ModEngine] Shutting down.");
			MELogClose();
		}
	}
	return TRUE;
}
