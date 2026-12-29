// Validates MatchD3D11VehL2 directly against all 6 DeferredContext *SetShaderResources
// functions in live C:\Windows\System32\d3d11.dll (10.0.26100.2222).
#include <windows.h>
#include <cstdio>
#include <cstdint>
#include "../src/dll/VehL2Pattern.h"

struct Case
{
	const char* name;
	DWORD64 rva;
	DWORD64 expectNextRva;
	VehL2Kind expectKind;
};

int main()
{
	HMODULE h = LoadLibraryW(L"C:\\Windows\\System32\\d3d11.dll");
	if (!h) { std::printf("FAIL: LoadLibraryW(d3d11.dll) err=%lu\n", GetLastError()); return 1; }
	auto base = reinterpret_cast<DWORD64>(h);
	auto dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(h);
	auto nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
	DWORD64 end = base + nt->OptionalHeader.SizeOfImage;

	const Case positives[] = {
		{ "SRV[0] Loop1 (Dec 29 crash)", 0x14c28b, 0x14c2d3, VehL2Kind::Loop1ShortRdx },
		{ "SRV[0] Loop2 (inline r14)",   0x14c33a, 0x14c3d9, VehL2Kind::Loop2Inline   },
		{ "SRV[1] Loop1 (short r8)",     0x14bfa0, 0x14bff1, VehL2Kind::Loop1ShortR8  },
		{ "SRV[1] Loop2 (cold r8)",      0x14c0f4, 0x14c046, VehL2Kind::ColdLoop2R8   },
		{ "SRV[2] Loop1 (short r8)",     0x14ba20, 0x14ba71, VehL2Kind::Loop1ShortR8  },
		{ "SRV[2] Loop2 (cold r8)",      0x14bb5b, 0x14bac1, VehL2Kind::ColdLoop2R8   },
		{ "SRV[3] Loop1 (cold r8)",      0x14b5a3, 0x14b4c1, VehL2Kind::ColdLoop1R8   },
		{ "SRV[3] Loop2 (cold r8)",      0x14b5f9, 0x14b516, VehL2Kind::ColdLoop2R8   },
		{ "SRV[4] Loop1 (cold r8 >320)", 0x14b10a, 0x14af71, VehL2Kind::ColdLoop1R8   },
		{ "SRV[4] Loop2 (cold r8)",      0x14b053, 0x14afc6, VehL2Kind::ColdLoop2R8   },
		{ "SRV[5] Loop1 (15916.dmp)",    0x14bcfd, 0x14bd4e, VehL2Kind::Loop1ShortR8  },
		{ "SRV[5] Loop2 (6392/14976)",   0x14be30, 0x14bda3, VehL2Kind::ColdLoop2R8   },
	};
	const DWORD64 negatives[] = { 0x14c230, 0x14c280, 0x14bcb0, 0x7b314 };

	int pass = 0, fail = 0;
	for (const auto& c : positives)
	{
		DWORD64 rip = base + c.rva;
		VehL2Match m;
		bool ok = MatchD3D11VehL2(reinterpret_cast<const unsigned char*>(rip), rip, base, end, m);
		DWORD64 gotNext = ok ? (m.nextRip - base) : 0;
		if (ok && m.kind == c.expectKind && gotNext == c.expectNextRva)
		{
			std::printf("PASS: %-28s rva=0x%llx -> next=0x%llx kind=%d\n",
				c.name, (unsigned long long)c.rva, (unsigned long long)gotNext, (int)m.kind);
			pass++;
		}
		else
		{
			std::printf("FAIL: %-28s ok=%d gotKind=%d expKind=%d gotNext=0x%llx expNext=0x%llx\n",
				c.name, ok ? 1 : 0, (int)m.kind, (int)c.expectKind,
				(unsigned long long)gotNext, (unsigned long long)c.expectNextRva);
			fail++;
		}
	}
	for (DWORD64 rva : negatives)
	{
		DWORD64 rip = base + rva;
		VehL2Match m;
		bool ok = MatchD3D11VehL2(reinterpret_cast<const unsigned char*>(rip), rip, base, end, m);
		if (!ok) { std::printf("PASS: negative rva=0x%llx rejected\n", (unsigned long long)rva); pass++; }
		else { std::printf("FAIL: negative rva=0x%llx falsely matched kind=%d\n", (unsigned long long)rva, (int)m.kind); fail++; }
	}
	VehL2Match m;
	if (!MatchD3D11VehL2(reinterpret_cast<const unsigned char*>(base), base, base, end, m) &&
		!MatchD3D11VehL2(nullptr, base + 0x14c28b, base, end, m))
	{
		std::printf("PASS: bounds/null checks rejected safely\n");
		pass++;
	}
	else { std::printf("FAIL: bounds/null check\n"); fail++; }

	std::printf("\nVEH_L2_ALL6_SUMMARY: PASS=%d FAIL=%d\n", pass, fail);
	return fail == 0 ? 0 : 1;
}
