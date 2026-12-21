#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include <vector>
#include <string>

#include "dll_build/ModEngineLog.h"
#include "dll_build/UpscalerConfig.h"
#include "dll_build/UpscalerShaders.h"
#include "dll_build/DxgiUpscaler.h"

// Minimal local logger definitions for standalone unit harness
bool gDebugLog = false;
void MELogInit() {}
void MELogClose() {}
void MELog(const wchar_t* fmt, ...)
{
	wchar_t wbuf[1024];
	va_list ap;
	va_start(ap, fmt);
	_vsnwprintf(wbuf, 1023, fmt, ap);
	va_end(ap);
	wbuf[1023] = L'\0';
	fprintf(stderr, "%ls\n", wbuf);
}
void MELogRaw(const wchar_t* line)
{
	wprintf(L"%ls\n", line ? line : L"");
}

typedef HRESULT(WINAPI* PFN_D3D11CreateDevice)(
	IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT,
	const D3D_FEATURE_LEVEL*, UINT, UINT,
	ID3D11Device**, D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);

static void DrawSinglePassForTest(DxgiUpscaler& u, ID3D11RenderTargetView* targetRTV, ID3D11PixelShader* ps, ID3D11ShaderResourceView* srcSrv)
{
	ID3D11ShaderResourceView* nullSrv[1] = { nullptr };
	u.ctx->PSSetShaderResources(0, 1, nullSrv);
	u.ctx->OMSetRenderTargets(0, nullptr, nullptr);
	D3D11_VIEWPORT vp = { 0.0f, 0.0f, (FLOAT)u.outW, (FLOAT)u.outH, 0.0f, 1.0f };
	u.ctx->RSSetViewports(1, &vp);
	u.ctx->RSSetState(u.rast);
	u.ctx->OMSetBlendState(u.blend, nullptr, 0xFFFFFFFF);
	u.ctx->OMSetDepthStencilState(u.depth, 0);
	u.ctx->IASetInputLayout(nullptr);
	u.ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	u.ctx->VSSetShader(u.shaders.vs, nullptr, 0);
	u.ctx->PSSetSamplers(0, 1, &u.smp);
	u.ctx->PSSetConstantBuffers(0, 1, &u.cb);
	u.ctx->OMSetRenderTargets(1, &targetRTV, nullptr);
	u.ctx->PSSetShader(ps, nullptr, 0);
	u.ctx->PSSetShaderResources(0, 1, &srcSrv);
	u.ctx->Draw(3, 0);
	u.ctx->PSSetShaderResources(0, 1, nullSrv);
	u.ctx->OMSetRenderTargets(0, nullptr, nullptr);
}

static bool ReadbackTextureRGBA8(ID3D11Device* dev, ID3D11DeviceContext* ctx, ID3D11Texture2D* tex, UINT w, UINT h, std::vector<unsigned char>& out)
{
	D3D11_TEXTURE2D_DESC sd = {};
	sd.Width = w;
	sd.Height = h;
	sd.MipLevels = 1;
	sd.ArraySize = 1;
	sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	sd.SampleDesc.Count = 1;
	sd.Usage = D3D11_USAGE_STAGING;
	sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

	ID3D11Texture2D* stg = nullptr;
	if (FAILED(dev->CreateTexture2D(&sd, nullptr, &stg)) || !stg) return false;
	ctx->CopyResource(stg, tex);

	D3D11_MAPPED_SUBRESOURCE ms = {};
	bool ok = SUCCEEDED(ctx->Map(stg, 0, D3D11_MAP_READ, 0, &ms));
	if (ok)
	{
		out.resize((size_t)w * h * 4);
		for (UINT y = 0; y < h; y++)
			memcpy(&out[(size_t)y * w * 4], (const unsigned char*)ms.pData + (size_t)y * ms.RowPitch, (size_t)w * 4);
		ctx->Unmap(stg, 0);
	}
	stg->Release();
	return ok;
}

static int Check(bool cond, const char* msg)
{
	if (!cond)
	{
		fprintf(stderr, "FAIL: %s\n", msg);
		return 1;
	}
	printf("PASS: %s\n", msg);
	return 0;
}

int main()
{
	int fails = 0;

	// 1. Test INI Config Load & Atomic Persistence
	wchar_t tmpIni[MAX_PATH] = {};
	GetTempPathW(MAX_PATH, tmpIni);
	wcscat(tmpIni, L"upscaler_v2_test.ini");
	DeleteFileW(tmpIni);
	WritePrivateProfileStringW(L"upscale", L"enableFsr1", L"1", tmpIni);
	WritePrivateProfileStringW(L"upscale", L"renderWidth", L"960", tmpIni);
	WritePrivateProfileStringW(L"upscale", L"renderHeight", L"540", tmpIni);
	WritePrivateProfileStringW(L"upscale", L"sharpnessPct", L"25", tmpIni);
	WritePrivateProfileStringW(L"upscale", L"fillScreen16x9", L"1", tmpIni);

	UpscalerConfig cfg;
	LoadUpscalerConfig(tmpIni, cfg);
	fails += Check(cfg.mode == UpscaleMode::Fast1Pass, "Legacy enableFsr1=1 maps to Fast1Pass");
	fails += Check(cfg.aspectMode == AspectMode::Stretch, "Legacy fillScreen16x9=1 maps to Stretch");
	cfg.mode = UpscaleMode::Fsr1Hq2Pass;
	cfg.aspectMode = AspectMode::Crop16x10;
	cfg.sharpnessPct = 15;
	cfg.edgeAA = 2;
	fails += Check(SaveUpscalerConfig(cfg), "SaveUpscalerConfig persists updated settings");

	UpscalerConfig reloaded;
	LoadUpscalerConfig(tmpIni, reloaded);
	fails += Check(reloaded.mode == UpscaleMode::Fsr1Hq2Pass && reloaded.aspectMode == AspectMode::Crop16x10 &&
		reloaded.sharpnessPct == 15 && reloaded.edgeAA == 2, "Reloaded INI preserves updated settings");
	DeleteFileW(tmpIni);

	// 2. Initialize offscreen D3D11 Hardware/WARP Device
	HMODULE hD3D11 = LoadLibraryW(L"d3d11.dll");
	auto fnCreateDev = (PFN_D3D11CreateDevice)GetProcAddress(hD3D11, "D3D11CreateDevice");
	ID3D11Device* dev = nullptr;
	ID3D11DeviceContext* ctx = nullptr;
	D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
	HRESULT hr = fnCreateDev(nullptr, D3D_DRIVER_TYPE_HARDWARE, NULL, 0, &fl, 1, D3D11_SDK_VERSION, &dev, nullptr, &ctx);
	if (FAILED(hr))
		hr = fnCreateDev(nullptr, D3D_DRIVER_TYPE_WARP, NULL, 0, &fl, 1, D3D11_SDK_VERSION, &dev, nullptr, &ctx);
	if (FAILED(hr) || !dev || !ctx)
	{
		fprintf(stderr, "FAIL: D3D11CreateDevice failed hr=0x%08X\n", (unsigned)hr);
		return 1;
	}

	// 3. Test Shader Compile, D3DCompiler_47 unload, DXBC Cache hit & CRC corruption rejection
	UpscalerShaderSet sh1;
	SIZE_T hlslLen = strlen(kUpscalerHlsl);
	UINT64 h = UpscalerShaderCache::Fnv1a64(kUpscalerHlsl, hlslLen);
	wchar_t cachePath[MAX_PATH] = {};
	UpscalerShaderCache::BuildCacheFilePath(h, cachePath, MAX_PATH);
	DeleteFileW(cachePath);

	fails += Check(UpscalerShaderCache::LoadOrCompile(dev, true, sh1), "Cold compile all 5 v2 shaders & write DXBC cache");
	fails += Check(GetModuleHandleW(L"D3DCompiler_47.dll") == NULL, "D3DCompiler_47.dll unloaded cleanly after compile");
	fails += Check(GetFileAttributesW(cachePath) != INVALID_FILE_ATTRIBUTES, "DXBC cache file created on disk");

	UpscalerShaderSet sh2;
	fails += Check(UpscalerShaderCache::LoadOrCompile(dev, true, sh2), "Warm load shaders from DXBC disk cache");
	fails += Check(GetModuleHandleW(L"D3DCompiler_47.dll") == NULL, "D3DCompiler_47.dll stays unloaded on warm cache hit");

	// Corrupt last byte of cache and verify CRC rejects it & rebuilds cleanly
	{
		HANDLE hf = CreateFileW(cachePath, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (hf != INVALID_HANDLE_VALUE)
		{
			LARGE_INTEGER sz = {};
			GetFileSizeEx(hf, &sz);
			if (sz.QuadPart > 8)
			{
				LARGE_INTEGER pos; pos.QuadPart = sz.QuadPart - 1;
				SetFilePointerEx(hf, pos, nullptr, FILE_BEGIN);
				unsigned char b = 0; DWORD rw = 0;
				ReadFile(hf, &b, 1, &rw, nullptr);
				b ^= 0x5A;
				SetFilePointerEx(hf, pos, nullptr, FILE_BEGIN);
				WriteFile(hf, &b, 1, &rw, nullptr);
			}
			CloseHandle(hf);
		}
		UpscalerShaderSet shCorrupt;
		fails += Check(!UpscalerShaderCache::TryLoadCached(dev, h, cachePath, shCorrupt), "CRC rejects corrupted DXBC cache");
		shCorrupt.Release();
	}
	sh1.Release();
	sh2.Release();
	DeleteFileW(cachePath);

	// 4. Test DxgiUpscaler Offscreen Rendering across Modes & Aspects
	DxgiUpscaler up;
	up.cfg.mode = UpscaleMode::Fast1Pass;
	up.cfg.aspectMode = AspectMode::Stretch;
	up.cfg.renderW = 960; up.cfg.renderH = 540;
	up.cfg.sharpnessPct = 25;
	up.cfg.edgeAA = 1;
	up.cfg.dither = true;
	up.cfg.shaderCache = false;
	bool initOk = up.EnsureDeviceAndShaders(dev);
	fails += Check(initOk, "DxgiUpscaler EnsureDeviceAndShaders");
	if (!initOk)
	{
		fprintf(stderr, "Aborting render checks because EnsureDeviceAndShaders failed.\n");
		return 1;
	}

	const UINT rw = 320, rh = 180, ow = 640, oh = 400; // exact 16:9 -> 16:10 scaled test geometry
	up.renderW = rw; up.renderH = rh; up.outW = ow; up.outH = oh; up.fmt = DXGI_FORMAT_R8G8B8A8_UNORM;

	D3D11_TEXTURE2D_DESC ltd = {};
	ltd.Width = rw; ltd.Height = rh; ltd.MipLevels = 1; ltd.ArraySize = 1;
	ltd.Format = DXGI_FORMAT_R8G8B8A8_UNORM; ltd.SampleDesc.Count = 1;
	ltd.Usage = D3D11_USAGE_DEFAULT;
	ltd.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
	fails += Check(SUCCEEDED(dev->CreateTexture2D(&ltd, nullptr, &up.lowResRT)) &&
		SUCCEEDED(dev->CreateShaderResourceView(up.lowResRT, nullptr, &up.lowResSRV)), "Create lowResRT/SRV");

	// Seed synthetic test image: dark bg (25,25,25), bright 1px spark at (80,90) = (255,255,255), diagonal staircase at x=160..200
	std::vector<unsigned char> seed((size_t)rw * rh * 4, 25);
	for (UINT y = 0; y < rh; y++)
	{
		for (UINT x = 0; x < rw; x++)
		{
			size_t idx = ((size_t)y * rw + x) * 4;
			unsigned char v = 25;
			if (x >= 20 && x <= 140 && y >= 20 && y <= 60)
				v = (unsigned char)(10 + ((x - 20) * 40) / 120); // low-contrast gradient to verify dither/no banding
			if ((int)x - (int)y > 60 && (int)x - (int)y < 64)
				v = 220; // diagonal edge staircase
			seed[idx + 0] = v; seed[idx + 1] = v; seed[idx + 2] = v; seed[idx + 3] = 255;
		}
	}
	{
		size_t sp = ((size_t)90 * rw + 80) * 4;
		seed[sp + 0] = 255; seed[sp + 1] = 255; seed[sp + 2] = 255; seed[sp + 3] = 255;
	}
	ctx->UpdateSubresource(up.lowResRT, 0, nullptr, seed.data(), rw * 4, 0);

	D3D11_TEXTURE2D_DESC otd = ltd;
	otd.Width = ow; otd.Height = oh;
	ID3D11Texture2D* outTex = nullptr;
	ID3D11RenderTargetView* outRTV = nullptr;
	fails += Check(SUCCEEDED(dev->CreateTexture2D(&otd, nullptr, &outTex)) &&
		SUCCEEDED(dev->CreateRenderTargetView(outTex, nullptr, &outRTV)), "Create output RT");

	up.resourcesReady = true;
	up.UpdateShaderConstants();
	fails += Check(up.easuTex == nullptr, "Fast1Pass leaves easuTex null (0 MiB intermediate RT)");

	// Render Fast1Pass
	DrawSinglePassForTest(up, outRTV, up.shaders.psFast, up.lowResSRV);
	std::vector<unsigned char> pxFast;
	fails += Check(ReadbackTextureRGBA8(dev, ctx, outTex, ow, oh, pxFast), "Readback Fast1Pass output");

	// Verify top & bottom borders are non-black in Stretch and spark didn't clip negative around neighbors
	double borderTop = pxFast[(1 * ow + ow / 2) * 4 + 0];
	fails += Check(borderTop >= 20.0 && borderTop <= 32.0, "Fast1Pass Stretch top border preserves expected bg intensity");
	int fastMinSpark = 255;
	for (int dy = -6; dy <= 6; dy++)
	{
		for (int dx = -6; dx <= 6; dx++)
		{
			int sx = 160 + dx, sy = 200 + dy;
			int v = pxFast[((size_t)sy * ow + sx) * 4];
			if (v < fastMinSpark) fastMinSpark = v;
		}
	}
	printf("INFO: Fast1Pass minNearSpark=%d (bg=25)\n", fastMinSpark);
	fails += Check(fastMinSpark >= 20, "Fast1Pass inline CAS prevents dark halo undershoot around isolated 255 spark");

	// Render Crop16x10 and verify left/right crop skips x<16 gradient bar
	up.cfg.aspectMode = AspectMode::Crop16x10;
	up.UpdateShaderConstants();
	DrawSinglePassForTest(up, outRTV, up.shaders.psFast, up.lowResSRV);
	std::vector<unsigned char> pxCrop;
	fails += Check(ReadbackTextureRGBA8(dev, ctx, outTex, ow, oh, pxCrop), "Readback Crop16x10 output");
	// At rw=320,rh=180 -> out 640x400, crop skips first 16 source px cleanly; row y=80 at x=0 maps from x=16 bg=25 instead of edge
	fails += Check(pxCrop[((size_t)20 * ow + 0) * 4] >= 20, "Crop16x10 left edge samples valid scene interior");

	// Render PSBilinear (live Off comparison bypass)
	DrawSinglePassForTest(up, outRTV, up.shaders.psBilinear, up.lowResSRV);
	std::vector<unsigned char> pxBil;
	fails += Check(ReadbackTextureRGBA8(dev, ctx, outTex, ow, oh, pxBil), "Readback PSBilinear output");
	fails += Check(pxBil[((size_t)(oh / 2) * ow + ow / 2) * 4] >= 20, "PSBilinear pass-through renders valid center pixel");

	// Render Fit16x9 and verify clean black letterbox bars top & bottom
	up.cfg.aspectMode = AspectMode::Fit16x9;
	up.UpdateShaderConstants();
	DrawSinglePassForTest(up, outRTV, up.shaders.psFast, up.lowResSRV);
	std::vector<unsigned char> pxFit;
	fails += Check(ReadbackTextureRGBA8(dev, ctx, outTex, ow, oh, pxFit), "Readback Fit16x9 output");
	// 640x360 fits inside 640x400 -> rows 0..19 & 380..399 must be crisp black (0)
	fails += Check(pxFit[(2 * ow + ow / 2) * 4] == 0 && pxFit[((oh - 3) * ow + ow / 2) * 4] == 0 && pxFit[((oh / 2) * ow + ow / 2) * 4] >= 20,
		"Fit16x9 emits clean top/bottom bars and live center");

	// Switch to Fsr1Hq2Pass lazily and verify easuTex allocation & fixed RCAS anti-ringing
	UpscalerConfig hqCfg = up.cfg;
	hqCfg.mode = UpscaleMode::Fsr1Hq2Pass;
	hqCfg.aspectMode = AspectMode::Stretch;
	up.ApplyLiveConfig(hqCfg);
	fails += Check(up.easuTex != nullptr, "Switching to Fsr1Hq2Pass lazily allocates easuTex");
	DrawSinglePassForTest(up, up.easuRTV, up.shaders.psEasu, up.lowResSRV);
	DrawSinglePassForTest(up, outRTV, up.shaders.psRcas, up.easuSRV);
	std::vector<unsigned char> pxHq;
	fails += Check(ReadbackTextureRGBA8(dev, ctx, outTex, ow, oh, pxHq), "Readback Fsr1Hq2Pass output");

	// Check dark ring around bright 1px spark at (80,90) -> mapped to ~(160, 200): minimum near spark must not undershoot bg 25 into crushed 0
	int minNearSpark = 255;
	for (int dy = -6; dy <= 6; dy++)
	{
		for (int dx = -6; dx <= 6; dx++)
		{
			int sx = 160 + dx, sy = 200 + dy;
			int v = pxHq[((size_t)sy * ow + sx) * 4];
			if (v < minNearSpark) minNearSpark = v;
		}
	}
	printf("INFO: Fsr1Hq2Pass minNearSpark=%d (bg=25)\n", minNearSpark);
	fails += Check(minNearSpark >= 15, "Fixed RCAS bounds dark halo around isolated 255 spark cleanly (>= 15, no 0-crush)");

	// Switch back to Fast1Pass -> verify easuTex is released cleanly
	UpscalerConfig fastCfg = up.cfg;
	fastCfg.mode = UpscaleMode::Fast1Pass;
	up.ApplyLiveConfig(fastCfg);
	fails += Check(up.easuTex == nullptr, "Switching back to Fast1Pass immediately frees easuTex");

	outRTV->Release();
	outTex->Release();
	up.Shutdown();
	ctx->Release();
	dev->Release();
	FreeLibrary(hD3D11);

	printf("\nTOTAL FAILURES: %d\n", fails);
	return fails ? 1 : 0;
}
