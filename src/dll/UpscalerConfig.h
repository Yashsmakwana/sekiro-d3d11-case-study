#pragma once
#include <windows.h>
#include <stdio.h>
#include <wchar.h>

enum class UpscaleMode : int
{
	Fast1Pass = 0,
	Fsr1Hq2Pass = 1,
	Off = 2
};

enum class AspectMode : int
{
	Stretch = 0,
	Crop16x10 = 1,
	Fit16x9 = 2
};

struct UpscalerConfig
{
	UpscaleMode mode = UpscaleMode::Fast1Pass;
	AspectMode aspectMode = AspectMode::Stretch;
	UINT renderW = 960;
	UINT renderH = 540;
	int sharpnessPct = 25;
	int edgeAA = 1; // 0=off, 1=light edge-only, 2=stronger
	bool dither = true;
	bool shaderCache = true;
	bool hotkeys = true;
	wchar_t iniPath[MAX_PATH] = {};
};

inline const wchar_t* UpscaleModeName(UpscaleMode m)
{
	switch (m)
	{
	case UpscaleMode::Fast1Pass:   return L"Fast1Pass";
	case UpscaleMode::Fsr1Hq2Pass: return L"FSR1_HQ_2Pass";
	default:                       return L"Off";
	}
}

inline const wchar_t* AspectModeName(AspectMode a)
{
	switch (a)
	{
	case AspectMode::Stretch:   return L"Stretch";
	case AspectMode::Crop16x10: return L"Crop16x10";
	default:                    return L"Fit16x9";
	}
}

inline int ClampInt(int v, int lo, int hi)
{
	return (v < lo) ? lo : ((v > hi) ? hi : v);
}

inline void LoadUpscalerConfig(const wchar_t* iniPath, UpscalerConfig& out)
{
	UpscalerConfig cfg;
	if (iniPath && iniPath[0])
		wcsncpy_s(cfg.iniPath, MAX_PATH, iniPath, _TRUNCATE);

	const wchar_t* path = cfg.iniPath[0] ? cfg.iniPath : L".\\upscaler.ini";
	int legacyEnable = (int)GetPrivateProfileIntW(L"upscale", L"enableFsr1", 1, path);
	int rawMode = (int)GetPrivateProfileIntW(L"upscale", L"mode", -1, path);
	if (rawMode >= 0 && rawMode <= 2)
		cfg.mode = (UpscaleMode)rawMode;
	else
		cfg.mode = (legacyEnable == 0) ? UpscaleMode::Off : UpscaleMode::Fast1Pass;

	int rw = (int)GetPrivateProfileIntW(L"upscale", L"renderWidth", 960, path);
	int rh = (int)GetPrivateProfileIntW(L"upscale", L"renderHeight", 540, path);
	if (rw >= 320) cfg.renderW = (UINT)rw;
	if (rh >= 200) cfg.renderH = (UINT)rh;

	cfg.sharpnessPct = ClampInt((int)GetPrivateProfileIntW(L"upscale", L"sharpnessPct", 25, path), 0, 100);

	int legacyFill = (int)GetPrivateProfileIntW(L"upscale", L"fillScreen16x9", 1, path);
	int rawAspect = (int)GetPrivateProfileIntW(L"upscale", L"aspectMode", -1, path);
	if (rawAspect >= 0 && rawAspect <= 2)
		cfg.aspectMode = (AspectMode)rawAspect;
	else
		cfg.aspectMode = (legacyFill == 0) ? AspectMode::Fit16x9 : AspectMode::Stretch;

	cfg.edgeAA = ClampInt((int)GetPrivateProfileIntW(L"upscale", L"edgeAA", 1, path), 0, 2);
	cfg.dither = (GetPrivateProfileIntW(L"upscale", L"dither", 1, path) != 0);
	cfg.shaderCache = (GetPrivateProfileIntW(L"upscale", L"shaderCache", 1, path) != 0);
	cfg.hotkeys = (GetPrivateProfileIntW(L"upscale", L"hotkeys", 1, path) != 0);

	out = cfg;
}

inline bool SaveUpscalerConfig(const UpscalerConfig& cfg)
{
	if (!cfg.iniPath[0]) return false;

	auto writeInt = [&](const wchar_t* key, int val) -> bool {
		wchar_t buf[32];
		_snwprintf_s(buf, _TRUNCATE, L"%d", val);
		return WritePrivateProfileStringW(L"upscale", key, buf, cfg.iniPath) != FALSE;
	};

	bool ok = true;
	ok &= writeInt(L"enableFsr1", cfg.mode == UpscaleMode::Off ? 0 : 1);
	ok &= writeInt(L"mode", (int)cfg.mode);
	ok &= writeInt(L"aspectMode", (int)cfg.aspectMode);
	ok &= writeInt(L"fillScreen16x9", cfg.aspectMode == AspectMode::Fit16x9 ? 0 : 1);
	ok &= writeInt(L"sharpnessPct", ClampInt(cfg.sharpnessPct, 0, 100));
	ok &= writeInt(L"edgeAA", ClampInt(cfg.edgeAA, 0, 2));
	ok &= writeInt(L"dither", cfg.dither ? 1 : 0);
	ok &= writeInt(L"shaderCache", cfg.shaderCache ? 1 : 0);
	ok &= writeInt(L"hotkeys", cfg.hotkeys ? 1 : 0);
	return ok;
}
