#pragma once
#include <windows.h>
#include <cstring>

// Shared Layer-2 d3d11.dll *SetShaderResources / UAV corrupt-view pattern matcher.
// Covers all 6 DeferredContext SRV setters in d3d11.dll 10.0.26100.2222:
//   - SRV[0] 0x14c230: Loop1 0x14c28b (test rdx,rdx; je +disp8; mov r9,[rdx+0x80]), Loop2 0x14c33a (inline r14/r13)
//   - SRV[1] 0x14bf60: Loop1 0x14bfa0 (r8/rax), Loop2 0x14c0f4 (cold r8/rsi)
//   - SRV[2] 0x14b9e0: Loop1 0x14ba20 (r8/rax), Loop2 0x14bb5b (cold r8/rsi)
//   - SRV[3] 0x14b470: Loop1 0x14b5a3 (cold r8/rax), Loop2 0x14b5f9 (cold r8/rsi)
//   - SRV[4] 0x14af20: Loop1 0x14b10a (cold r8/rax, d=0x1a2), Loop2 0x14b053 (cold r8/rsi)
//   - SRV[5] 0x14bcb0: Loop1 0x14bcfd (r8/rax), Loop2 0x14be30 (cold r8/rsi)
// Note: This buys crash survivability against garbage view pointers that pass shape checks
// (e.g. 0x3F800000, 0x801000020). It does NOT fix upstream object-lifetime corruption.

enum class VehL2Kind : int
{
	None = 0,
	Loop1ShortR8 = 1,
	Loop1ShortRdx = 2,
	Loop2Inline = 3,
	ColdLoop1R8 = 4,
	ColdLoop2R8 = 5,
};

struct VehL2Match
{
	VehL2Kind kind = VehL2Kind::None;
	DWORD64 nextRip = 0;
	unsigned disp = 0;
};

static inline bool MatchD3D11VehL2(const unsigned char* code, DWORD64 rip, DWORD64 base, DWORD64 end, VehL2Match& out)
{
	out = {};
	if (!code || !base || rip < base + 16 || rip + 12 > end)
		return false;

	static const unsigned char movRaxR8[7]   = { 0x49, 0x8B, 0x80, 0x80, 0x00, 0x00, 0x00 };
	static const unsigned char movR9Rdx[7]   = { 0x4C, 0x8B, 0x8A, 0x80, 0x00, 0x00, 0x00 };
	static const unsigned char movRsiR8[7]   = { 0x49, 0x8B, 0xB0, 0x80, 0x00, 0x00, 0x00 };
	static const unsigned char movR13R14[7] = { 0x4D, 0x8B, 0xAE, 0x80, 0x00, 0x00, 0x00 };

	// 2a: Loop 1 short jz (r8/rax or rdx/r9)
	bool isLoop1R8  = (code[-5] == 0x4D && code[-4] == 0x85 && code[-3] == 0xC0 && code[-2] == 0x74 &&
		memcmp(code, movRaxR8, sizeof(movRaxR8)) == 0);
	bool isLoop1Rdx = (code[-5] == 0x48 && code[-4] == 0x85 && code[-3] == 0xD2 && code[-2] == 0x74 &&
		memcmp(code, movR9Rdx, sizeof(movR9Rdx)) == 0);
	if (isLoop1R8 || isLoop1Rdx)
	{
		signed char disp = (signed char)code[-1];
		if (disp >= 0x10 && rip + (DWORD64)disp + 4 <= end)
		{
			out.kind = isLoop1Rdx ? VehL2Kind::Loop1ShortRdx : VehL2Kind::Loop1ShortR8;
			out.nextRip = rip + (DWORD64)disp;
			out.disp = (unsigned)(unsigned char)disp;
			return true;
		}
	}

	// 2b: Inline Loop 2 near jz (r8/rsi or r14/r13)
	bool isInlineSrv = (code[-9] == 0x4D && code[-8] == 0x85 && code[-7] == 0xC0 && code[-6] == 0x0F && code[-5] == 0x84 &&
		memcmp(code, movRsiR8, sizeof(movRsiR8)) == 0);
	bool isInlineUav = (code[-9] == 0x4D && code[-8] == 0x85 && code[-7] == 0xF6 && code[-6] == 0x0F && code[-5] == 0x84 &&
		memcmp(code, movR13R14, sizeof(movR13R14)) == 0);
	if (isInlineSrv || isInlineUav)
	{
		INT32 disp32 = 0;
		memcpy(&disp32, code - 4, 4);
		if (disp32 >= 0x10 && disp32 < 0x1000 && rip + (DWORD64)disp32 + 4 <= end)
		{
			out.kind = VehL2Kind::Loop2Inline;
			out.nextRip = rip + (DWORD64)disp32;
			out.disp = (unsigned)disp32;
			return true;
		}
	}

	// 2c: Cold Loop 1 (mov rax,[r8+0x80]) & cold Loop 2 (mov rsi,[r8+0x80]) via test r8,r8; jne rel32
	bool isColdLoop1 = (memcmp(code, movRaxR8, sizeof(movRaxR8)) == 0);
	bool isColdLoop2 = (memcmp(code, movRsiR8, sizeof(movRsiR8)) == 0);
	if (isColdLoop1 || isColdLoop2)
	{
		DWORD64 maxBack = rip - (base + 16);
		if (maxBack > 512) maxBack = 512;
		for (DWORD64 d = 12; d <= maxBack; d++)
		{
			const unsigned char* p = code - d;
			if (p[0] == 0x4D && p[1] == 0x85 && p[2] == 0xC0 && p[3] == 0x0F && p[4] == 0x85)
			{
				INT32 rel32 = 0;
				memcpy(&rel32, p + 5, 4);
				if ((INT64)(d - 9) == (INT64)rel32)
				{
					out.kind = isColdLoop1 ? VehL2Kind::ColdLoop1R8 : VehL2Kind::ColdLoop2R8;
					out.nextRip = (DWORD64)(p + 9);
					out.disp = (unsigned)d;
					return true;
				}
			}
		}
	}
	return false;
}
