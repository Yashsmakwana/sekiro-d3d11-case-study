#pragma once
#include <d3d11.h>
#include <dxgi.h>
#include <math.h>
#include "UpscalerConfig.h"
#include "UpscalerShaders.h"
#include "ModEngineLog.h"

typedef HRESULT(STDMETHODCALLTYPE* PFN_SwapGetBuffer)(
	IDXGISwapChain* pSwapChain, UINT Buffer, REFIID riid, void** ppSurface);

// Decoupled DX11 Spatial Upscaler (Mode 0: Zero-VRAM Fast1Pass, Mode 1: Lazy 10-bit FSR1 HQ, Mode 2: Off)
class DxgiUpscaler
{
public:
	bool shadersReady = false;
	bool resourcesReady = false;
	UpscalerConfig cfg;

	UINT renderW = 0, renderH = 0;
	UINT outW = 0, outH = 0;
	DXGI_FORMAT fmt = DXGI_FORMAT_R8G8B8A8_UNORM;
	DXGI_FORMAT hqFormat = DXGI_FORMAT_UNKNOWN;

	IUnknown* devIdentity = nullptr;
	ID3D11Device* dev = nullptr;
	ID3D11DeviceContext* ctx = nullptr;

	ID3D11Texture2D* lowResRT = nullptr;
	ID3D11ShaderResourceView* lowResSRV = nullptr;

	// Allocated strictly when cfg.mode == UpscaleMode::Fsr1Hq2Pass
	ID3D11Texture2D* easuTex = nullptr;
	ID3D11RenderTargetView* easuRTV = nullptr;
	ID3D11ShaderResourceView* easuSRV = nullptr;

	ID3D11Texture2D* cachedBackTex = nullptr;
	ID3D11RenderTargetView* realBackRTV = nullptr;

	UpscalerShaderSet shaders;
	ID3D11Buffer* cb = nullptr;
	ID3D11SamplerState* smp = nullptr;
	ID3D11RasterizerState* rast = nullptr;
	ID3D11BlendState* blend = nullptr;
	ID3D11DepthStencilState* depth = nullptr;

	void ReleaseBackBufferRTV()
	{
		if (realBackRTV)   { realBackRTV->Release();   realBackRTV = nullptr; }
		if (cachedBackTex) { cachedBackTex->Release(); cachedBackTex = nullptr; }
	}

	void ReleaseHqResources()
	{
		if (easuSRV) { easuSRV->Release(); easuSRV = nullptr; }
		if (easuRTV) { easuRTV->Release(); easuRTV = nullptr; }
		if (easuTex) { easuTex->Release(); easuTex = nullptr; }
	}

	void ReleaseSizeResources()
	{
		resourcesReady = false;
		ReleaseBackBufferRTV();
		ReleaseHqResources();
		if (lowResSRV) { lowResSRV->Release(); lowResSRV = nullptr; }
		if (lowResRT)  { lowResRT->Release();  lowResRT = nullptr; }
	}

	void Shutdown()
	{
		ReleaseSizeResources();
		shadersReady = false;
		hqFormat = DXGI_FORMAT_UNKNOWN;
		if (cb)    { cb->Release();    cb = nullptr; }
		if (smp)   { smp->Release();   smp = nullptr; }
		if (rast)  { rast->Release();  rast = nullptr; }
		if (blend) { blend->Release(); blend = nullptr; }
		if (depth) { depth->Release(); depth = nullptr; }
		shaders.Release();
		if (ctx) { ctx->Release(); ctx = nullptr; }
		if (dev) { dev->Release(); dev = nullptr; }
		devIdentity = nullptr;
	}

	bool EnsureDeviceAndShaders(IUnknown* pDeviceUnk)
	{
		if (!pDeviceUnk) return false;

		ID3D11Device* inDev = nullptr;
		if (FAILED(pDeviceUnk->QueryInterface(__uuidof(ID3D11Device), (void**)&inDev)) || !inDev)
		{
			MELog(L"[Upscaler] QueryInterface(ID3D11Device) failed");
			return false;
		}

		// Recover cleanly if the game recreated its device or hit a GPU TDR/removal
		if (shadersReady && (dev == inDev) && dev->GetDeviceRemovedReason() == S_OK)
		{
			inDev->Release();
			return true;
		}
		if (shadersReady)
		{
			MELog(L"[Upscaler] Device changed or removed (reason=0x%08X); rebuilding pipeline cleanly.",
				dev ? (unsigned)dev->GetDeviceRemovedReason() : 0u);
			Shutdown();
		}

		dev = inDev;
		devIdentity = pDeviceUnk;
		dev->GetImmediateContext(&ctx);
		if (!ctx)
		{
			MELog(L"[Upscaler] GetImmediateContext failed");
			Shutdown();
			return false;
		}

		if (!UpscalerShaderCache::LoadOrCompile(dev, cfg.shaderCache, shaders))
		{
			Shutdown();
			return false;
		}

		D3D11_BUFFER_DESC cbd = {};
		cbd.ByteWidth = 96; // 6 x float4 (con0..con5)
		cbd.Usage = D3D11_USAGE_DEFAULT;
		cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
		if (FAILED(dev->CreateBuffer(&cbd, nullptr, &cb))) { Shutdown(); return false; }

		D3D11_SAMPLER_DESC sd = {};
		sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
		sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
		sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
		sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
		sd.MaxLOD = D3D11_FLOAT32_MAX;
		if (FAILED(dev->CreateSamplerState(&sd, &smp))) { Shutdown(); return false; }

		D3D11_RASTERIZER_DESC rd = {};
		rd.FillMode = D3D11_FILL_SOLID;
		rd.CullMode = D3D11_CULL_NONE;
		rd.DepthClipEnable = TRUE;
		rd.ScissorEnable = FALSE;
		if (FAILED(dev->CreateRasterizerState(&rd, &rast))) { Shutdown(); return false; }

		D3D11_BLEND_DESC bd = {};
		bd.RenderTarget[0].BlendEnable = FALSE;
		bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
		if (FAILED(dev->CreateBlendState(&bd, &blend))) { Shutdown(); return false; }

		D3D11_DEPTH_STENCIL_DESC dsd = {};
		dsd.DepthEnable = FALSE;
		dsd.StencilEnable = FALSE;
		if (FAILED(dev->CreateDepthStencilState(&dsd, &depth))) { Shutdown(); return false; }

		// Prefer 10-bit intermediate RGB for Pass1->Pass2 when HQ 2-pass is enabled (same 32bpp VRAM, 4x gradient precision)
		UINT supp = 0;
		if (SUCCEEDED(dev->CheckFormatSupport(DXGI_FORMAT_R10G10B10A2_UNORM, &supp)) &&
			(supp & D3D11_FORMAT_SUPPORT_RENDER_TARGET) &&
			(supp & D3D11_FORMAT_SUPPORT_SHADER_SAMPLE))
		{
			hqFormat = DXGI_FORMAT_R10G10B10A2_UNORM;
		}

		shadersReady = true;
		return true;
	}

	bool UpdateBackBufferRTV(IDXGISwapChain* sc, PFN_SwapGetBuffer origGetBuffer)
	{
		if (!dev || !sc || !origGetBuffer) return false;
		ID3D11Texture2D* pBack = nullptr;
		HRESULT hr = origGetBuffer(sc, 0, __uuidof(ID3D11Texture2D), (void**)&pBack);
		if (FAILED(hr) || !pBack)
		{
			MELog(L"[Upscaler] origGetBuffer(0) failed: 0x%08X", (unsigned)hr);
			return false;
		}
		if (realBackRTV && cachedBackTex == pBack)
		{
			pBack->Release();
			return true;
		}
		ReleaseBackBufferRTV();
		hr = dev->CreateRenderTargetView(pBack, nullptr, &realBackRTV);
		if (FAILED(hr) || !realBackRTV)
		{
			pBack->Release();
			MELog(L"[Upscaler] CreateRenderTargetView(realBack) failed: 0x%08X", (unsigned)hr);
			return false;
		}
		cachedBackTex = pBack; // Keeps RefCount alive across frame rotations
		return true;
	}

	bool EnsureHqTarget()
	{
		if (easuTex && easuRTV && easuSRV) return true;
		if (!dev || outW == 0 || outH == 0) return false;

		ReleaseHqResources();
		DXGI_FORMAT useHqFmt = (hqFormat != DXGI_FORMAT_UNKNOWN) ? hqFormat : fmt;
		D3D11_TEXTURE2D_DESC td = {};
		td.Width = outW;
		td.Height = outH;
		td.MipLevels = 1;
		td.ArraySize = 1;
		td.Format = useHqFmt;
		td.SampleDesc.Count = 1;
		td.Usage = D3D11_USAGE_DEFAULT;
		td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

		if (FAILED(dev->CreateTexture2D(&td, nullptr, &easuTex)) || !easuTex)
		{
			if (useHqFmt != fmt)
			{
				td.Format = fmt;
				useHqFmt = fmt;
				if (FAILED(dev->CreateTexture2D(&td, nullptr, &easuTex)) || !easuTex)
				{
					ReleaseHqResources();
					return false;
				}
			}
			else
			{
				ReleaseHqResources();
				return false;
			}
		}
		if (FAILED(dev->CreateRenderTargetView(easuTex, nullptr, &easuRTV)) || !easuRTV ||
			FAILED(dev->CreateShaderResourceView(easuTex, nullptr, &easuSRV)) || !easuSRV)
		{
			ReleaseHqResources();
			return false;
		}
		MELog(L"[Upscaler] Allocated lazy HQ intermediate %ux%u (fmt=%u, ~%.2f MiB)",
			outW, outH, (unsigned)useHqFmt, (double)(outW * outH * 4ULL) / (1024.0 * 1024.0));
		return true;
	}

	void UpdateShaderConstants()
	{
		if (!ctx || !cb || renderW == 0 || renderH == 0 || outW == 0 || outH == 0) return;

		float rwF = (float)renderW, rhF = (float)renderH;
		float owF = (float)outW,    ohF = (float)outH;

		// Detect centered 16:9 viewport when render target is taller (e.g. 960x600)
		float activeW = rwF, activeH = rhF, offY = 0.0f;
		if (rhF * 16.0f > rwF * 9.0f + 2.0f)
		{
			activeH = floorf(rwF * 9.0f / 16.0f + 0.5f);
			offY = floorf((rhF - activeH) * 0.5f);
		}

		float srcX = 0.0f, srcW = activeW;
		float dstX0 = 0.0f, dstY0 = 0.0f, dstX1 = owF, dstY1 = ohF;

		if (cfg.aspectMode == AspectMode::Crop16x10)
		{
			float outAspect = owF / ohF;
			float targetSrcW = activeH * outAspect;
			if (targetSrcW < activeW - 1.0f)
			{
				srcW = targetSrcW;
				srcX = (activeW - srcW) * 0.5f;
			}
		}
		else if (cfg.aspectMode == AspectMode::Fit16x9)
		{
			float srcAspect = activeW / activeH;
			float fitH = floorf(owF / srcAspect + 0.5f);
			if (fitH < ohF - 1.0f)
			{
				dstY0 = floorf((ohF - fitH) * 0.5f);
				dstY1 = dstY0 + fitH;
			}
			else
			{
				float fitW = floorf(ohF * srcAspect + 0.5f);
				if (fitW < owF - 1.0f)
				{
					dstX0 = floorf((owF - fitW) * 0.5f);
					dstX1 = dstX0 + fitW;
				}
			}
		}

		float dstW = (dstX1 > dstX0) ? (dstX1 - dstX0) : 1.0f;
		float dstH = (dstY1 > dstY0) ? (dstY1 - dstY0) : 1.0f;
		float sharpStops = (float)cfg.sharpnessPct / 100.0f;
		float rcasScale = (sharpStops >= 2.0f) ? 0.0f : powf(2.0f, -sharpStops);
		float edgeStrength = (cfg.edgeAA == 0) ? 0.0f : ((cfg.edgeAA == 1) ? 0.55f : 0.90f);

		float cbData[24] = {
			// con0
			srcW / dstW, activeH / dstH,
			0.5f * (srcW / dstW) - 0.5f + srcX, 0.5f * (activeH / dstH) - 0.5f + offY,
			// con1
			1.0f / rwF, 1.0f / rhF, 1.0f / rwF, -1.0f / rhF,
			// con2
			-1.0f / rwF, 2.0f / rhF, 1.0f / rwF, 2.0f / rhF,
			// con3
			edgeStrength, 4.0f / rhF, rcasScale, cfg.dither ? 1.0f : 0.0f,
			// con4 (only trigger border clamp if black bars exist vertically inside lowResRT)
			offY, offY + activeH - 1.0f, rwF - 1.0f, (offY > 0.5f) ? 1.0f : 0.0f,
			// con5
			dstX0, dstY0, dstX1, dstY1
		};
		ctx->UpdateSubresource(cb, 0, nullptr, cbData, 0, 0);
	}

	void ApplyLiveConfig(const UpscalerConfig& newCfg)
	{
		cfg = newCfg;
		if (!resourcesReady) return;

		if (cfg.mode == UpscaleMode::Fsr1Hq2Pass)
			EnsureHqTarget();
		else
			ReleaseHqResources();

		UpdateShaderConstants();
	}

	bool EnsureSizeResources(UINT rw, UINT rh, UINT ow, UINT oh, DXGI_FORMAT targetFmt, IDXGISwapChain* sc, PFN_SwapGetBuffer origGetBuffer)
	{
		if (!shadersReady || !dev || !ctx || rw == 0 || rh == 0 || ow == 0 || oh == 0)
			return false;

		bool needRebuild = !resourcesReady || rw != renderW || rh != renderH || ow != outW || oh != outH || targetFmt != fmt;
		if (needRebuild)
		{
			ReleaseSizeResources();
			renderW = rw; renderH = rh; outW = ow; outH = oh; fmt = targetFmt;

			D3D11_TEXTURE2D_DESC td = {};
			td.Width = rw;
			td.Height = rh;
			td.MipLevels = 1;
			td.ArraySize = 1;
			td.Format = fmt;
			td.SampleDesc.Count = 1;
			td.Usage = D3D11_USAGE_DEFAULT;
			td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
			if (FAILED(dev->CreateTexture2D(&td, nullptr, &lowResRT)) || !lowResRT) return false;
			if (FAILED(dev->CreateShaderResourceView(lowResRT, nullptr, &lowResSRV)) || !lowResSRV) return false;

			if (cfg.mode == UpscaleMode::Fsr1Hq2Pass && !EnsureHqTarget())
			{
				MELog(L"[Upscaler] HQ target alloc failed; falling back cleanly to Fast1Pass.");
				cfg.mode = UpscaleMode::Fast1Pass;
			}

			resourcesReady = true;
			UpdateShaderConstants();
			MELog(L"[Upscaler] Ready: mode=%ls aspect=%ls render=%ux%u -> out=%ux%u lowRes=~%.2f MiB easu=~%.2f MiB sharp=%d%% edgeAA=%d dither=%d",
				UpscaleModeName(cfg.mode), AspectModeName(cfg.aspectMode), rw, rh, ow, oh,
				(double)((UINT64)rw * rh * 4ULL) / (1024.0 * 1024.0),
				easuTex ? ((double)((UINT64)ow * oh * 4ULL) / (1024.0 * 1024.0)) : 0.0,
				cfg.sharpnessPct, cfg.edgeAA, (int)cfg.dither);
		}
		else if (cfg.mode == UpscaleMode::Fsr1Hq2Pass && !easuTex)
		{
			EnsureHqTarget();
			UpdateShaderConstants();
		}
		return UpdateBackBufferRTV(sc, origGetBuffer);
	}

	void RenderUpscale(IDXGISwapChain* sc, PFN_SwapGetBuffer origGetBuffer)
	{
		if (!shadersReady || !resourcesReady || !ctx) return;
		if (!UpdateBackBufferRTV(sc, origGetBuffer)) return;

		bool useBilinear = (cfg.mode == UpscaleMode::Off);
		bool useHq = (!useBilinear && cfg.mode == UpscaleMode::Fsr1Hq2Pass) && EnsureHqTarget();

		// RAII stack guard saving active D3D11 pipeline state cleanly around Present draws
		ID3D11RenderTargetView* oldRTV[8] = {};
		ID3D11DepthStencilView* oldDSV = nullptr;
		ctx->OMGetRenderTargets(8, oldRTV, &oldDSV);

		UINT numVps = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
		D3D11_VIEWPORT oldVps[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
		ctx->RSGetViewports(&numVps, oldVps);

		ID3D11RasterizerState* oldRast = nullptr;
		ctx->RSGetState(&oldRast);
		ID3D11BlendState* oldBlend = nullptr;
		FLOAT oldBlendFactor[4] = {};
		UINT oldSampleMask = 0xFFFFFFFF;
		ctx->OMGetBlendState(&oldBlend, oldBlendFactor, &oldSampleMask);
		ID3D11DepthStencilState* oldDepth = nullptr;
		UINT oldStencilRef = 0;
		ctx->OMGetDepthStencilState(&oldDepth, &oldStencilRef);

		ID3D11InputLayout* oldIL = nullptr;
		ctx->IAGetInputLayout(&oldIL);
		D3D11_PRIMITIVE_TOPOLOGY oldTopo = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
		ctx->IAGetPrimitiveTopology(&oldTopo);

		ID3D11VertexShader* oldVS = nullptr;
		ctx->VSGetShader(&oldVS, nullptr, nullptr);
		ID3D11PixelShader* oldPS = nullptr;
		ctx->PSGetShader(&oldPS, nullptr, nullptr);
		ID3D11GeometryShader* oldGS = nullptr;
		ctx->GSGetShader(&oldGS, nullptr, nullptr);
		ID3D11HullShader* oldHS = nullptr;
		ctx->HSGetShader(&oldHS, nullptr, nullptr);
		ID3D11DomainShader* oldDS = nullptr;
		ctx->DSGetShader(&oldDS, nullptr, nullptr);

		ID3D11ShaderResourceView* oldSRV = nullptr;
		ctx->PSGetShaderResources(0, 1, &oldSRV);
		ID3D11Buffer* oldCB = nullptr;
		ctx->PSGetConstantBuffers(0, 1, &oldCB);
		ID3D11SamplerState* oldSmp = nullptr;
		ctx->PSGetSamplers(0, 1, &oldSmp);

		ID3D11ShaderResourceView* nullSrv[1] = { nullptr };
		ctx->PSSetShaderResources(0, 1, nullSrv);
		ctx->OMSetRenderTargets(0, nullptr, nullptr);

		D3D11_VIEWPORT vp = { 0.0f, 0.0f, (FLOAT)outW, (FLOAT)outH, 0.0f, 1.0f };
		ctx->RSSetViewports(1, &vp);
		ctx->RSSetState(rast);
		ctx->OMSetBlendState(blend, nullptr, 0xFFFFFFFF);
		ctx->OMSetDepthStencilState(depth, 0);
		ctx->IASetInputLayout(nullptr);
		ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx->VSSetShader(shaders.vs, nullptr, 0);
		if (oldGS) ctx->GSSetShader(nullptr, nullptr, 0);
		if (oldHS) ctx->HSSetShader(nullptr, nullptr, 0);
		if (oldDS) ctx->DSSetShader(nullptr, nullptr, 0);
		ctx->PSSetSamplers(0, 1, &smp);
		ctx->PSSetConstantBuffers(0, 1, &cb);

		if (useBilinear)
		{
			ctx->OMSetRenderTargets(1, &realBackRTV, nullptr);
			ctx->PSSetShader(shaders.psBilinear, nullptr, 0);
			ctx->PSSetShaderResources(0, 1, &lowResSRV);
			ctx->Draw(3, 0);
		}
		else if (useHq)
		{
			ctx->OMSetRenderTargets(1, &easuRTV, nullptr);
			ctx->PSSetShader(shaders.psEasu, nullptr, 0);
			ctx->PSSetShaderResources(0, 1, &lowResSRV);
			ctx->Draw(3, 0);

			ctx->PSSetShaderResources(0, 1, nullSrv);
			ctx->OMSetRenderTargets(1, &realBackRTV, nullptr);
			ctx->PSSetShader(shaders.psRcas, nullptr, 0);
			ctx->PSSetShaderResources(0, 1, &easuSRV);
			ctx->Draw(3, 0);
		}
		else
		{
			ctx->OMSetRenderTargets(1, &realBackRTV, nullptr);
			ctx->PSSetShader(shaders.psFast, nullptr, 0);
			ctx->PSSetShaderResources(0, 1, &lowResSRV);
			ctx->Draw(3, 0);
		}

		ctx->PSSetShaderResources(0, 1, nullSrv);
		ctx->OMSetRenderTargets(8, oldRTV, oldDSV);
		for (int i = 0; i < 8; i++) if (oldRTV[i]) oldRTV[i]->Release();
		if (oldDSV) oldDSV->Release();

		ctx->RSSetViewports(numVps, oldVps);
		ctx->RSSetState(oldRast); if (oldRast) oldRast->Release();
		ctx->OMSetBlendState(oldBlend, oldBlendFactor, oldSampleMask); if (oldBlend) oldBlend->Release();
		ctx->OMSetDepthStencilState(oldDepth, oldStencilRef); if (oldDepth) oldDepth->Release();
		ctx->IASetInputLayout(oldIL); if (oldIL) oldIL->Release();
		ctx->IASetPrimitiveTopology(oldTopo);

		ctx->VSSetShader(oldVS, nullptr, 0); if (oldVS) oldVS->Release();
		ctx->PSSetShader(oldPS, nullptr, 0); if (oldPS) oldPS->Release();
		if (oldGS) { ctx->GSSetShader(oldGS, nullptr, 0); oldGS->Release(); }
		if (oldHS) { ctx->HSSetShader(oldHS, nullptr, 0); oldHS->Release(); }
		if (oldDS) { ctx->DSSetShader(oldDS, nullptr, 0); oldDS->Release(); }

		ctx->PSSetShaderResources(0, 1, &oldSRV); if (oldSRV) oldSRV->Release();
		ctx->PSSetConstantBuffers(0, 1, &oldCB); if (oldCB) oldCB->Release();
		ctx->PSSetSamplers(0, 1, &oldSmp); if (oldSmp) oldSmp->Release();
	}
};
