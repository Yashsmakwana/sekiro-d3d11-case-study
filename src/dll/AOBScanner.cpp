#include "AOBScanner.h"
#include "ModEngineLog.h"
#include <psapi.h>
#include <string.h>

AOBScanner* AOBScanner::mSingleton = nullptr;

AOBScanner::AOBScanner()
{
	HMODULE hExe = GetModuleHandleW(NULL);
	mBaseOffset = (LPVOID)hExe;

	if (hExe)
	{
		auto dos = (PIMAGE_DOS_HEADER)hExe;
		if (dos->e_magic == IMAGE_DOS_SIGNATURE)
		{
			auto nt = (PIMAGE_NT_HEADERS)((const unsigned char*)hExe + dos->e_lfanew);
			if (nt->Signature == IMAGE_NT_SIGNATURE)
			{
				auto sec = IMAGE_FIRST_SECTION(nt);
				for (WORD i = 0; i < nt->FileHeader.NumberOfSections; i++, sec++)
				{
					if (strncmp((const char*)sec->Name, ".text", 5) == 0)
					{
						MemRange r;
						r.start = (const unsigned char*)hExe + sec->VirtualAddress;
						r.size = sec->Misc.VirtualSize;
						mSections.push_back(r);
					}
				}
			}
		}
	}

	MELog(L"[ModEngine] Detected base module offset at %p", mBaseOffset);
	MELog(L"[ModEngine] AOB Scanner Initialized (%zu .text section(s))", mSections.size());
}

AOBScanner::~AOBScanner() {}

AOBScanner* AOBScanner::GetSingleton()
{
	if (mSingleton == nullptr)
		mSingleton = new AOBScanner();
	return mSingleton;
}

void* AOBScanner::Scan(unsigned short aob[], int numberOfBytes)
{
	for (const auto& sec : mSections)
	{
		if (sec.size < (size_t)numberOfBytes) continue;
		const unsigned char* end = sec.start + sec.size - numberOfBytes;
		for (const unsigned char* addr = sec.start; addr <= end; addr++)
		{
			bool found = true;
			for (int j = 0; j < numberOfBytes; j++)
			{
				if (aob[j] < 256 && addr[j] != (unsigned char)(aob[j] & 0xFF))
				{
					found = false;
					break;
				}
			}
			if (found)
				return (void*)addr;
		}
	}
	return NULL;
}

void* AOBScanner::ScanMasked(const unsigned char* aob, const unsigned char* mask, int numberOfBytes)
{
	auto matches = ScanAllMasked(aob, mask, numberOfBytes);
	return matches.empty() ? NULL : matches[0];
}

std::vector<void*> AOBScanner::ScanAllMasked(const unsigned char* aob, const unsigned char* mask, int numberOfBytes)
{
	std::vector<void*> results;
	for (const auto& sec : mSections)
	{
		if (sec.size < (size_t)numberOfBytes) continue;
		const unsigned char* end = sec.start + sec.size - numberOfBytes;
		for (const unsigned char* addr = sec.start; addr <= end; addr++)
		{
			bool found = true;
			for (int j = 0; j < numberOfBytes; j++)
			{
				if (!mask[j] && addr[j] != aob[j])
				{
					found = false;
					break;
				}
			}
			if (found)
				results.push_back((void*)addr);
		}
	}
	return results;
}

bool AOBScanner::IsInTextSection(const void* addr) const
{
	const unsigned char* p = (const unsigned char*)addr;
	for (const auto& sec : mSections)
	{
		if (p >= sec.start && p < sec.start + sec.size)
			return true;
	}
	return false;
}
