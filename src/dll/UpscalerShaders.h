#pragma once
#include <d3d11.h>
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include "ModEngineLog.h"

typedef HRESULT(WINAPI* PFN_D3DCompile)(
	LPCVOID pSrcData, SIZE_T SrcDataSize, LPCSTR pSourceName,
	const void* pDefines, void* pInclude,
	LPCSTR pEntrypoint, LPCSTR pTarget,
	UINT Flags1, UINT Flags2,
	ID3DBlob** ppCode, ID3DBlob** ppErrorMsgs);

static const char* kUpscalerHlsl = R"HLSL(
cbuffer FsrCB : register(b0)
{
    float4 con0; // srcScaleX, srcScaleY, srcBiasX, srcBiasY
    float4 con1; // 1/rw, 1/rh, 1/rw, -1/rh
    float4 con2; // -1/rw, 2/rh, 1/rw, 2/rh
    float4 con3; // edgeAAStrength, 4/rh, rcasScale, ditherEnabled
    float4 con4; // activeMinX, activeMinY, activeMaxX, activeMaxY
    float4 con5; // dstOriginX, dstOriginY, dstEndX, dstEndY
};

Texture2D gSrc : register(t0);
SamplerState gLin : register(s0);

struct VSOut
{
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};

VSOut VSMain(uint id : SV_VertexID)
{
    VSOut o;
    float2 uv = float2((id << 1) & 2, id & 2);
    o.uv = uv;
    o.pos = float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    return o;
}

float APrxLoRcpF1(float a) { return 1.0 / max(abs(a), 1e-6); }
float APrxLoRsqF1(float a) { return rsqrt(max(a, 1e-6)); }

float3 ApplyIgnDither(float3 col, float2 posPx)
{
    if (con3.w > 0.5)
    {
        float ign = frac(52.9829189 * frac(dot(posPx, float2(0.06711056, 0.00583715))));
        col += (ign - 0.5) / 255.0;
    }
    return saturate(col);
}

void FsrEasuTapF(
    inout float3 aC, inout float aW,
    float2 off, float2 dir, float2 len,
    float lob, float clp, float3 c)
{
    float2 v;
    v.x = off.x * dir.x + off.y * dir.y;
    v.y = off.x * (-dir.y) + off.y * dir.x;
    v *= len;
    float d2 = min(dot(v, v), clp);
    float wB = 0.4 * d2 - 1.0;
    float wA = lob * d2 - 1.0;
    wB *= wB;
    wA *= wA;
    wB = 1.5625 * wB - 0.5625;
    float w = wB * wA;
    aC += c * w;
    aW += w;
}

void FsrEasuSetF(
    inout float2 dir, inout float len,
    float2 pp, bool biS, bool biT, bool biU, bool biV,
    float lA, float lB, float lC, float lD, float lE)
{
    float w = 0.0;
    if (biS) w = (1.0 - pp.x) * (1.0 - pp.y);
    if (biT) w = pp.x * (1.0 - pp.y);
    if (biU) w = (1.0 - pp.x) * pp.y;
    if (biV) w = pp.x * pp.y;

    float dc = lD - lC;
    float cb = lC - lB;
    float lenX = APrxLoRcpF1(max(abs(dc), abs(cb)));
    float dirX = lD - lB;
    dir.x += dirX * w;
    lenX = saturate(abs(dirX) * lenX);
    lenX *= lenX;
    len += lenX * w;

    float ec = lE - lC;
    float ca = lC - lA;
    float lenY = APrxLoRcpF1(max(abs(ec), abs(ca)));
    float dirY = lE - lA;
    dir.y += dirY * w;
    lenY = saturate(abs(dirY) * lenY);
    lenY *= lenY;
    len += lenY * w;
}

void Fetch12Taps(
    float2 fp,
    out float4 bczzR, out float4 bczzG, out float4 bczzB,
    out float4 ijfeR, out float4 ijfeG, out float4 ijfeB,
    out float4 klhgR, out float4 klhgG, out float4 klhgB,
    out float4 zzonR, out float4 zzonG, out float4 zzonB)
{
    int minY = (int)con4.x;
    int maxY = (int)con4.y;
    int maxX = (int)con4.z;
    int fpY = (int)fp.y;

    // Border clamp is only triggered when a 16:9 viewport is vertically padded inside a 16:10 render target
    [branch] if (con4.w > 0.5 && (fpY <= minY + 1 || fpY >= maxY - 2))
    {
        int2 fi = int2(fp);
        int2 lo = int2(0, minY);
        int2 hi = int2(maxX, maxY);
        #define FSR_TAP(dx, dy) gSrc.Load(int3(clamp(fi + int2(dx, dy), lo, hi), 0)).rgb
        float3 bT = FSR_TAP( 0, -1), cT = FSR_TAP( 1, -1);
        float3 iT = FSR_TAP(-1,  1), jT = FSR_TAP( 0,  1), fT = FSR_TAP( 0,  0), eT = FSR_TAP(-1,  0);
        float3 kT = FSR_TAP( 1,  1), lT = FSR_TAP( 2,  1), hT = FSR_TAP( 2,  0), gT = FSR_TAP( 1,  0);
        float3 oT = FSR_TAP( 1,  2), nT = FSR_TAP( 0,  2);
        #undef FSR_TAP
        bczzR = float4(bT.r, cT.r, 0.0, 0.0); bczzG = float4(bT.g, cT.g, 0.0, 0.0); bczzB = float4(bT.b, cT.b, 0.0, 0.0);
        ijfeR = float4(iT.r, jT.r, fT.r, eT.r); ijfeG = float4(iT.g, jT.g, fT.g, eT.g); ijfeB = float4(iT.b, jT.b, fT.b, eT.b);
        klhgR = float4(kT.r, lT.r, hT.r, gT.r); klhgG = float4(kT.g, lT.g, hT.g, gT.g); klhgB = float4(kT.b, lT.b, hT.b, gT.b);
        zzonR = float4(0.0, 0.0, oT.r, nT.r); zzonG = float4(0.0, 0.0, oT.g, nT.g); zzonB = float4(0.0, 0.0, oT.b, nT.b);
    }
    else
    {
        float2 p0 = fp * con1.xy + con1.zw;
        float2 p1 = p0 + con2.xy;
        float2 p2 = p0 + con2.zw;
        float2 p3 = p0 + float2(0.0, con3.y);
        bczzR = gSrc.GatherRed(gLin, p0);
        bczzG = gSrc.GatherGreen(gLin, p0);
        bczzB = gSrc.GatherBlue(gLin, p0);
        ijfeR = gSrc.GatherRed(gLin, p1);
        ijfeG = gSrc.GatherGreen(gLin, p1);
        ijfeB = gSrc.GatherBlue(gLin, p1);
        klhgR = gSrc.GatherRed(gLin, p2);
        klhgG = gSrc.GatherGreen(gLin, p2);
        klhgB = gSrc.GatherBlue(gLin, p2);
        zzonR = gSrc.GatherRed(gLin, p3);
        zzonG = gSrc.GatherGreen(gLin, p3);
        zzonB = gSrc.GatherBlue(gLin, p3);
    }
}

float3 EvalEasuCore(
    float2 pp,
    float4 bczzR, float4 bczzG, float4 bczzB,
    float4 ijfeR, float4 ijfeG, float4 ijfeB,
    float4 klhgR, float4 klhgG, float4 klhgB,
    float4 zzonR, float4 zzonG, float4 zzonB,
    out float3 min4Out, out float3 max4Out, out float3 bilOut, out float edgeWeightOut)
{
    float4 bczzL = bczzB * 0.5 + (bczzR * 0.5 + bczzG);
    float4 ijfeL = ijfeB * 0.5 + (ijfeR * 0.5 + ijfeG);
    float4 klhgL = klhgB * 0.5 + (klhgR * 0.5 + klhgG);
    float4 zzonL = zzonB * 0.5 + (zzonR * 0.5 + zzonG);

    float bL = bczzL.x, cL = bczzL.y;
    float iL = ijfeL.x, jL = ijfeL.y, fL = ijfeL.z, eL = ijfeL.w;
    float kL = klhgL.x, lL = klhgL.y, hL = klhgL.z, gL = klhgL.w;
    float oL = zzonL.z, nL = zzonL.w;

    float2 dir = 0.0;
    float len = 0.0;
    FsrEasuSetF(dir, len, pp, true,  false, false, false, bL, eL, fL, gL, jL);
    FsrEasuSetF(dir, len, pp, false, true,  false, false, cL, fL, gL, hL, kL);
    FsrEasuSetF(dir, len, pp, false, false, true,  false, fL, iL, jL, kL, nL);
    FsrEasuSetF(dir, len, pp, false, false, false, true,  gL, jL, kL, lL, oL);

    float2 dir2 = dir * dir;
    float dirR = dir2.x + dir2.y;
    bool zro = dirR < (1.0 / 32768.0);
    dirR = APrxLoRsqF1(dirR);
    dirR = zro ? 1.0 : dirR;
    dir.x = zro ? 1.0 : dir.x;
    dir *= dirR;

    len = len * 0.5;
    len *= len;

    float mn4L = min(min(fL, gL), min(jL, kL));
    float mx4L = max(max(fL, gL), max(jL, kL));
    // Trigger edge-only staircase softening strictly on sharp high-contrast geometric edges
    float spanL = mx4L - mn4L;
    edgeWeightOut = saturate((spanL - 0.16) * 2.5) * saturate(con3.x);

    float stretch = (dir.x * dir.x + dir.y * dir.y) * APrxLoRcpF1(max(abs(dir.x), abs(dir.y)));
    float2 len2 = float2(1.0 + (stretch - 1.0) * len, 1.0 - 0.5 * len);
    float lobTarget = lerp(0.21, 0.34, edgeWeightOut * (1.0 - len * 0.45));
    float lob = 0.5 + (lobTarget - 0.5) * len;
    len2.x += edgeWeightOut * 0.25 * (1.0 - len);
    float clp = APrxLoRcpF1(lob);

    float3 fC = float3(ijfeR.z, ijfeG.z, ijfeB.z);
    float3 gC = float3(klhgR.w, klhgG.w, klhgB.w);
    float3 jC = float3(ijfeR.y, ijfeG.y, ijfeB.y);
    float3 kC = float3(klhgR.x, klhgG.x, klhgB.x);

    min4Out = min(min(fC, gC), min(jC, kC));
    max4Out = max(max(fC, gC), max(jC, kC));
    bilOut = lerp(lerp(fC, gC, pp.x), lerp(jC, kC, pp.x), pp.y);

    float3 aC = 0.0;
    float aW = 0.0;
    FsrEasuTapF(aC, aW, float2( 0.0,-1.0) - pp, dir, len2, lob, clp, float3(bczzR.x, bczzG.x, bczzB.x));
    FsrEasuTapF(aC, aW, float2( 1.0,-1.0) - pp, dir, len2, lob, clp, float3(bczzR.y, bczzG.y, bczzB.y));
    FsrEasuTapF(aC, aW, float2(-1.0, 1.0) - pp, dir, len2, lob, clp, float3(ijfeR.x, ijfeG.x, ijfeB.x));
    FsrEasuTapF(aC, aW, float2( 0.0, 1.0) - pp, dir, len2, lob, clp, jC);
    FsrEasuTapF(aC, aW, float2( 0.0, 0.0) - pp, dir, len2, lob, clp, fC);
    FsrEasuTapF(aC, aW, float2(-1.0, 0.0) - pp, dir, len2, lob, clp, float3(ijfeR.w, ijfeG.w, ijfeB.w));
    FsrEasuTapF(aC, aW, float2( 1.0, 1.0) - pp, dir, len2, lob, clp, kC);
    FsrEasuTapF(aC, aW, float2( 2.0, 1.0) - pp, dir, len2, lob, clp, float3(klhgR.y, klhgG.y, klhgB.y));
    FsrEasuTapF(aC, aW, float2( 2.0, 0.0) - pp, dir, len2, lob, clp, float3(klhgR.z, klhgG.z, klhgB.z));
    FsrEasuTapF(aC, aW, float2( 1.0, 0.0) - pp, dir, len2, lob, clp, gC);
    FsrEasuTapF(aC, aW, float2( 1.0, 2.0) - pp, dir, len2, lob, clp, float3(zzonR.z, zzonG.z, zzonB.z));
    FsrEasuTapF(aC, aW, float2( 0.0, 2.0) - pp, dir, len2, lob, clp, float3(zzonR.w, zzonG.w, zzonB.w));

    return min(max4Out, max(min4Out, aC / max(aW, 1e-6)));
}

// Compute safe center-inclusive RCAS lobe weight over 5-tap cross (from AMD ffx_fsr1.h)
float3 ApplyRcasCross(float3 b, float3 d, float3 e, float3 f, float3 h, float strength)
{
    float3 mn4 = min(min(b, d), min(f, h));
    float3 mx4 = max(max(b, d), max(f, h));
    float3 mn5 = min(mn4, e);
    float3 mx5 = max(mx4, e);
    float2 peakC = float2(1.0, -4.0);
    float3 hitMin = mn5 / max(4.0 * mx4, 1e-5);
    float3 hitMax = (peakC.x - mx5) / min(4.0 * mn4 + peakC.y, -1e-5);
    float3 lobeRGB = max(-hitMin, hitMax);
    float lobe = max(-0.1875, min(max(lobeRGB.r, max(lobeRGB.g, lobeRGB.b)), 0.0)) * strength;
    float rcpL = 1.0 / (4.0 * lobe + 1.0);
    return saturate((lobe * (b + d + f + h) + e) * rcpL);
}

bool InsideActiveOutputRect(float2 posPx)
{
    return (posPx.x >= con5.x && posPx.y >= con5.y && posPx.x < con5.z && posPx.y < con5.w);
}

// Mode 0 (Default, 0 MiB intermediate RT): 12-tap directional EASU + edge-AA + inline cross-CAS sharpen + IGN dither
float4 PSFast1Pass(VSOut inp) : SV_Target
{
    float2 posPx = floor(inp.pos.xy);
    if (!InsideActiveOutputRect(posPx))
        return float4(0.0, 0.0, 0.0, 1.0);

    float2 pp = (posPx - con5.xy) * con0.xy + con0.zw;
    float2 fp = floor(pp);
    pp -= fp;

    float4 bczzR, bczzG, bczzB;
    float4 ijfeR, ijfeG, ijfeB;
    float4 klhgR, klhgG, klhgB;
    float4 zzonR, zzonG, zzonB;
    Fetch12Taps(fp, bczzR, bczzG, bczzB, ijfeR, ijfeG, ijfeB, klhgR, klhgG, klhgB, zzonR, zzonG, zzonB);

    float3 min4, max4, bil;
    float edgeW;
    float3 easuCol = EvalEasuCore(pp, bczzR, bczzG, bczzB, ijfeR, ijfeG, ijfeB, klhgR, klhgG, klhgB, zzonR, zzonG, zzonB, min4, max4, bil, edgeW);

    // Every corner in the 2x2 quad (f, g, j, k) already has all 4 cross neighbors in registers
    float3 bC = float3(bczzR.x, bczzG.x, bczzB.x);
    float3 cC = float3(bczzR.y, bczzG.y, bczzB.y);
    float3 iC = float3(ijfeR.x, ijfeG.x, ijfeB.x);
    float3 jC = float3(ijfeR.y, ijfeG.y, ijfeB.y);
    float3 fC = float3(ijfeR.z, ijfeG.z, ijfeB.z);
    float3 eC = float3(ijfeR.w, ijfeG.w, ijfeB.w);
    float3 kC = float3(klhgR.x, klhgG.x, klhgB.x);
    float3 lC = float3(klhgR.y, klhgG.y, klhgB.y);
    float3 hC = float3(klhgR.z, klhgG.z, klhgB.z);
    float3 gC = float3(klhgR.w, klhgG.w, klhgB.w);
    float3 oC = float3(zzonR.z, zzonG.z, zzonB.z);
    float3 nC = float3(zzonR.w, zzonG.w, zzonB.w);

    float sharpStrength = con3.z * (1.0 - edgeW * 0.25);
    float3 fS = ApplyRcasCross(bC, eC, fC, gC, jC, sharpStrength);
    float3 gS = ApplyRcasCross(cC, fC, gC, hC, kC, sharpStrength);
    float3 jS = ApplyRcasCross(fC, iC, jC, kC, nC, sharpStrength);
    float3 kS = ApplyRcasCross(gC, jC, kC, lC, oC, sharpStrength);

    float3 bilSharp = lerp(lerp(fS, gS, pp.x), lerp(jS, kS, pp.x), pp.y);
    float3 col = easuCol + (bilSharp - bil) + (easuCol - bil) * (0.28 * sharpStrength);

    float3 mnSharp = min(min(fS, gS), min(jS, kS));
    float3 mxSharp = max(max(fS, gS), max(jS, kS));
    col = min(max(max4, mxSharp), max(min(min4, mnSharp), col));

    return float4(ApplyIgnDither(col, posPx), 1.0);
}

// Mode 1 Pass 1: Fixed EASU -> intermediate 10-bit easuTex
float4 PSEasu(VSOut inp) : SV_Target
{
    float2 posPx = floor(inp.pos.xy);
    if (!InsideActiveOutputRect(posPx))
        return float4(0.0, 0.0, 0.0, 1.0);

    float2 pp = (posPx - con5.xy) * con0.xy + con0.zw;
    float2 fp = floor(pp);
    pp -= fp;

    float4 bczzR, bczzG, bczzB;
    float4 ijfeR, ijfeG, ijfeB;
    float4 klhgR, klhgG, klhgB;
    float4 zzonR, zzonG, zzonB;
    Fetch12Taps(fp, bczzR, bczzG, bczzB, ijfeR, ijfeG, ijfeB, klhgR, klhgG, klhgB, zzonR, zzonG, zzonB);

    float3 min4, max4, bil;
    float edgeW;
    float3 col = EvalEasuCore(pp, bczzR, bczzG, bczzB, ijfeR, ijfeG, ijfeB, klhgR, klhgG, klhgB, zzonR, zzonG, zzonB, min4, max4, bil, edgeW);
    return float4(saturate(col), 1.0);
}

// Mode 1 Pass 2: Fixed AMD RCAS (center-inclusive min/max bounds) + IGN dither
float4 PSRcas(VSOut inp) : SV_Target
{
    float2 posPx = floor(inp.pos.xy);
    if (!InsideActiveOutputRect(posPx))
        return float4(0.0, 0.0, 0.0, 1.0);

    int3 sp = int3(int2(posPx), 0);
    int2 lo = int2(con5.xy);
    int2 hi = int2(con5.zw) - 1;
    float3 b = gSrc.Load(int3(clamp(sp.xy + int2(0, -1), lo, hi), 0)).rgb;
    float3 d = gSrc.Load(int3(clamp(sp.xy + int2(-1, 0), lo, hi), 0)).rgb;
    float3 e = gSrc.Load(sp).rgb;
    float3 f = gSrc.Load(int3(clamp(sp.xy + int2(1,  0), lo, hi), 0)).rgb;
    float3 h = gSrc.Load(int3(clamp(sp.xy + int2(0,  1), lo, hi), 0)).rgb;

    float3 col = ApplyRcasCross(b, d, e, f, h, con3.z);
    return float4(ApplyIgnDither(col, posPx), 1.0);
}
// Bypass / Raw Bilinear comparison shader (used when live hotkey toggles Off mid-session)
float4 PSBilinear(VSOut inp) : SV_Target
{
    float2 posPx = floor(inp.pos.xy);
    if (!InsideActiveOutputRect(posPx))
        return float4(0.0, 0.0, 0.0, 1.0);
    float2 pp = (posPx - con5.xy) * con0.xy + con0.zw;
    float2 lo = float2(0.0, con4.x) + 0.5;
    float2 hi = float2(con4.z, con4.y) - 0.5;
    float2 clampedPx = (con4.w > 0.5) ? clamp(pp + 0.5, lo, hi) : (pp + 0.5);
    return float4(gSrc.Sample(gLin, clampedPx * con1.xy).rgb, 1.0);
}
)HLSL";

struct UpscalerShaderSet
{
	ID3D11VertexShader* vs = nullptr;
	ID3D11PixelShader* psFast = nullptr;
	ID3D11PixelShader* psEasu = nullptr;
	ID3D11PixelShader* psRcas = nullptr;
	ID3D11PixelShader* psBilinear = nullptr;

	void Release()
	{
		if (psBilinear) { psBilinear->Release(); psBilinear = nullptr; }
		if (psRcas)     { psRcas->Release();     psRcas = nullptr;     }
		if (psEasu)     { psEasu->Release();     psEasu = nullptr;     }
		if (psFast)     { psFast->Release();     psFast = nullptr;     }
		if (vs)         { vs->Release();         vs = nullptr;         }
	}
};

namespace UpscalerShaderCache
{
#pragma pack(push, 1)
	struct CacheHeader
	{
		UINT32 magic;
		UINT32 version;
		UINT64 hlslHash;
		UINT32 vsSize;
		UINT32 psFastSize;
		UINT32 psEasuSize;
		UINT32 psRcasSize;
		UINT32 psBilSize;
		UINT32 payloadCrc;
	};
#pragma pack(pop)

	static constexpr UINT32 kMagic = 0x32564355u; // 'UCV2'
	static constexpr UINT32 kVersion = 3u;

	inline UINT64 Fnv1a64(const void* data, size_t len)
	{
		const unsigned char* p = (const unsigned char*)data;
		UINT64 h = 14695981039346656037ULL;
		for (size_t i = 0; i < len; i++)
		{
			h ^= (UINT64)p[i];
			h *= 1099511628211ULL;
		}
		return h;
	}

	inline UINT32 Crc32(const unsigned char* p, size_t len)
	{
		UINT32 crc = 0xFFFFFFFFu;
		for (size_t i = 0; i < len; i++)
		{
			crc ^= p[i];
			for (int b = 0; b < 8; b++)
				crc = (crc & 1u) ? ((crc >> 1) ^ 0xEDB88320u) : (crc >> 1);
		}
		return crc ^ 0xFFFFFFFFu;
	}

	inline void BuildCacheFilePath(UINT64 hash, wchar_t* outPath, size_t cap)
	{
		wchar_t dir[MAX_PATH] = {};
		DWORD n = GetModuleFileNameW(NULL, dir, MAX_PATH);
		if (n > 0 && n < MAX_PATH)
		{
			wchar_t* slash = wcsrchr(dir, L'\\');
			if (slash) slash[1] = L'\0';
		}
		else
		{
			wcscpy_s(dir, MAX_PATH, L".\\");
		}
		_snwprintf_s(outPath, cap, _TRUNCATE, L"%lsshader_cache\\upscaler_v%u_%016llx.dxbc", dir, kVersion, (unsigned long long)hash);
	}

	inline void EnsureParentDir(const wchar_t* filePath)
	{
		wchar_t dir[MAX_PATH] = {};
		wcsncpy_s(dir, MAX_PATH, filePath, _TRUNCATE);
		wchar_t* slash = wcsrchr(dir, L'\\');
		if (slash)
		{
			*slash = L'\0';
			CreateDirectoryW(dir, nullptr);
		}
	}

	inline bool CreateShadersFromBlobs(
		ID3D11Device* dev,
		const void* vsPtr, SIZE_T vsLen,
		const void* fastPtr, SIZE_T fastLen,
		const void* easuPtr, SIZE_T easuLen,
		const void* rcasPtr, SIZE_T rcasLen,
		const void* bilPtr, SIZE_T bilLen,
		UpscalerShaderSet& out)
	{
		UpscalerShaderSet tmp;
		HRESULT h1 = dev->CreateVertexShader(vsPtr, vsLen, nullptr, &tmp.vs);
		HRESULT h2 = dev->CreatePixelShader(fastPtr, fastLen, nullptr, &tmp.psFast);
		HRESULT h3 = dev->CreatePixelShader(easuPtr, easuLen, nullptr, &tmp.psEasu);
		HRESULT h4 = dev->CreatePixelShader(rcasPtr, rcasLen, nullptr, &tmp.psRcas);
		HRESULT h5 = dev->CreatePixelShader(bilPtr, bilLen, nullptr, &tmp.psBilinear);
		if (FAILED(h1) || FAILED(h2) || FAILED(h3) || FAILED(h4) || FAILED(h5) ||
			!tmp.vs || !tmp.psFast || !tmp.psEasu || !tmp.psRcas || !tmp.psBilinear)
		{
			MELog(L"[Upscaler] CreateShader failed: 0x%08X / 0x%08X / 0x%08X / 0x%08X / 0x%08X",
				(unsigned)h1, (unsigned)h2, (unsigned)h3, (unsigned)h4, (unsigned)h5);
			tmp.Release();
			return false;
		}
		out.Release();
		out = tmp;
		return true;
	}

	inline bool TryLoadCached(ID3D11Device* dev, UINT64 hlslHash, const wchar_t* path, UpscalerShaderSet& out)
	{
		HANDLE hf = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (hf == INVALID_HANDLE_VALUE) return false;

		LARGE_INTEGER fsz = {};
		if (!GetFileSizeEx(hf, &fsz) || fsz.QuadPart < (LONGLONG)sizeof(CacheHeader) || fsz.QuadPart > (4LL << 20))
		{
			CloseHandle(hf);
			return false;
		}

		DWORD totalBytes = (DWORD)fsz.QuadPart;
		unsigned char* buf = (unsigned char*)HeapAlloc(GetProcessHeap(), 0, totalBytes);
		if (!buf) { CloseHandle(hf); return false; }

		DWORD readBytes = 0;
		BOOL okRead = ReadFile(hf, buf, totalBytes, &readBytes, nullptr);
		CloseHandle(hf);
		if (!okRead || readBytes != totalBytes)
		{
			HeapFree(GetProcessHeap(), 0, buf);
			return false;
		}

		const CacheHeader* hdr = (const CacheHeader*)buf;
		UINT64 expectedPayload = (UINT64)hdr->vsSize + hdr->psFastSize + hdr->psEasuSize + hdr->psRcasSize + hdr->psBilSize;
		if (hdr->magic != kMagic || hdr->version != kVersion || hdr->hlslHash != hlslHash ||
			hdr->vsSize == 0 || hdr->psFastSize == 0 || hdr->psEasuSize == 0 || hdr->psRcasSize == 0 || hdr->psBilSize == 0 ||
			sizeof(CacheHeader) + expectedPayload != totalBytes)
		{
			HeapFree(GetProcessHeap(), 0, buf);
			return false;
		}

		const unsigned char* payload = buf + sizeof(CacheHeader);
		if (Crc32(payload, (size_t)expectedPayload) != hdr->payloadCrc)
		{
			HeapFree(GetProcessHeap(), 0, buf);
			return false;
		}

		const unsigned char* pVs   = payload;
		const unsigned char* pFast = pVs + hdr->vsSize;
		const unsigned char* pEasu = pFast + hdr->psFastSize;
		const unsigned char* pRcas = pEasu + hdr->psEasuSize;
		const unsigned char* pBil  = pRcas + hdr->psRcasSize;
		bool ok = CreateShadersFromBlobs(dev, pVs, hdr->vsSize, pFast, hdr->psFastSize, pEasu, hdr->psEasuSize, pRcas, hdr->psRcasSize, pBil, hdr->psBilSize, out);
		HeapFree(GetProcessHeap(), 0, buf);
		if (ok)
			MELog(L"[Upscaler] Loaded cached DXBC blobs (%u B) without D3DCompiler_47.", totalBytes);
		return ok;
	}

	inline void TrySaveCached(
		UINT64 hlslHash, const wchar_t* path,
		ID3DBlob* bVs, ID3DBlob* bFast, ID3DBlob* bEasu, ID3DBlob* bRcas, ID3DBlob* bBil)
	{
		EnsureParentDir(path);
		UINT32 szVs   = (UINT32)bVs->GetBufferSize();
		UINT32 szFast = (UINT32)bFast->GetBufferSize();
		UINT32 szEasu = (UINT32)bEasu->GetBufferSize();
		UINT32 szRcas = (UINT32)bRcas->GetBufferSize();
		UINT32 szBil  = (UINT32)bBil->GetBufferSize();
		SIZE_T payloadSz = (SIZE_T)szVs + szFast + szEasu + szRcas + szBil;
		SIZE_T totalSz = sizeof(CacheHeader) + payloadSz;

		unsigned char* buf = (unsigned char*)HeapAlloc(GetProcessHeap(), 0, totalSz);
		if (!buf) return;

		unsigned char* payload = buf + sizeof(CacheHeader);
		memcpy(payload, bVs->GetBufferPointer(), szVs);
		memcpy(payload + szVs, bFast->GetBufferPointer(), szFast);
		memcpy(payload + szVs + szFast, bEasu->GetBufferPointer(), szEasu);
		memcpy(payload + szVs + szFast + szEasu, bRcas->GetBufferPointer(), szRcas);
		memcpy(payload + szVs + szFast + szEasu + szRcas, bBil->GetBufferPointer(), szBil);

		CacheHeader* hdr = (CacheHeader*)buf;
		hdr->magic = kMagic;
		hdr->version = kVersion;
		hdr->hlslHash = hlslHash;
		hdr->vsSize = szVs;
		hdr->psFastSize = szFast;
		hdr->psEasuSize = szEasu;
		hdr->psRcasSize = szRcas;
		hdr->psBilSize = szBil;
		hdr->payloadCrc = Crc32(payload, payloadSz);

		wchar_t tmpPath[MAX_PATH] = {};
		_snwprintf_s(tmpPath, MAX_PATH, _TRUNCATE, L"%ls.tmp", path);
		HANDLE hf = CreateFileW(tmpPath, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (hf != INVALID_HANDLE_VALUE)
		{
			DWORD written = 0;
			BOOL okW = WriteFile(hf, buf, (DWORD)totalSz, &written, nullptr) && written == totalSz;
			FlushFileBuffers(hf);
			CloseHandle(hf);
			if (okW)
			{
				if (MoveFileExW(tmpPath, path, MOVEFILE_REPLACE_EXISTING))
					MELog(L"[Upscaler] Saved compiled DXBC cache (%zu B) -> %ls", totalSz, path);
				else
					DeleteFileW(tmpPath);
			}
			else
			{
				DeleteFileW(tmpPath);
			}
		}
		HeapFree(GetProcessHeap(), 0, buf);
	}

	inline bool LoadOrCompile(ID3D11Device* dev, bool allowDiskCache, UpscalerShaderSet& out)
	{
		SIZE_T hlslLen = strlen(kUpscalerHlsl);
		UINT64 hlslHash = Fnv1a64(kUpscalerHlsl, hlslLen);
		wchar_t cachePath[MAX_PATH] = {};
		if (allowDiskCache)
		{
			BuildCacheFilePath(hlslHash, cachePath, MAX_PATH);
			if (TryLoadCached(dev, hlslHash, cachePath, out))
				return true;
		}

		HMODULE hCompiler = LoadLibraryW(L"D3DCompiler_47.dll");
		if (!hCompiler)
		{
			MELog(L"[Upscaler] Failed to load D3DCompiler_47.dll (err=%lu)", GetLastError());
			return false;
		}
		auto fnCompile = (PFN_D3DCompile)GetProcAddress(hCompiler, "D3DCompile");
		if (!fnCompile)
		{
			MELog(L"[Upscaler] D3DCompile export missing");
			FreeLibrary(hCompiler);
			return false;
		}

		ID3DBlob* bVs = nullptr;
		ID3DBlob* bFast = nullptr;
		ID3DBlob* bEasu = nullptr;
		ID3DBlob* bRcas = nullptr;
		ID3DBlob* bBil = nullptr;
		auto compileOne = [&](const char* entry, const char* target, ID3DBlob** outBlob) -> bool {
			ID3DBlob* bErr = nullptr;
			HRESULT hr = fnCompile(kUpscalerHlsl, hlslLen, "upscaler_v2.hlsl", nullptr, nullptr, entry, target, (1u << 15), 0, outBlob, &bErr);
			if (FAILED(hr) || !*outBlob)
			{
				const char* msg = bErr ? (const char*)bErr->GetBufferPointer() : "unknown";
				MELog(L"[Upscaler] Shader compile failed (%S): hr=0x%08X %S", entry, (unsigned)hr, msg);
				if (bErr) bErr->Release();
				return false;
			}
			if (bErr) bErr->Release();
			return true;
		};

		bool ok = compileOne("VSMain", "vs_5_0", &bVs) &&
			compileOne("PSFast1Pass", "ps_5_0", &bFast) &&
			compileOne("PSEasu", "ps_5_0", &bEasu) &&
			compileOne("PSRcas", "ps_5_0", &bRcas) &&
			compileOne("PSBilinear", "ps_5_0", &bBil);

		if (ok)
		{
			ok = CreateShadersFromBlobs(
				dev,
				bVs->GetBufferPointer(), bVs->GetBufferSize(),
				bFast->GetBufferPointer(), bFast->GetBufferSize(),
				bEasu->GetBufferPointer(), bEasu->GetBufferSize(),
				bRcas->GetBufferPointer(), bRcas->GetBufferSize(),
				bBil->GetBufferPointer(), bBil->GetBufferSize(),
				out);
			if (ok && allowDiskCache)
				TrySaveCached(hlslHash, cachePath, bVs, bFast, bEasu, bRcas, bBil);
			if (ok)
				MELog(L"[Upscaler] Compiled v2 shaders (Fast1Pass + Fixed EASU/RCAS + Bilinear); unloading D3DCompiler_47.");
		}

		if (bVs)   bVs->Release();
		if (bFast) bFast->Release();
		if (bEasu) bEasu->Release();
		if (bRcas) bRcas->Release();
		if (bBil)  bBil->Release();
		// Always unload compiler DLL to avoid pinning compiler code/heap pages in the game process
		FreeLibrary(hCompiler);
		return ok;
	}
}
