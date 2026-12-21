#pragma once
#include "MinHook/include/MinHook.h"
#include <windows.h>
#include <vector>

class AOBScanner
{
private:
	struct MemRange {
		const unsigned char* start;
		size_t size;
	};
	std::vector<MemRange> mSections;
	LPVOID mBaseOffset;
	static AOBScanner *mSingleton;

public:
	AOBScanner();
	~AOBScanner();

	static AOBScanner* GetSingleton();
	void* Scan(unsigned short aob[], int numberOfBytes);
	void* ScanMasked(const unsigned char* aob, const unsigned char* mask, int numberOfBytes);
	std::vector<void*> ScanAllMasked(const unsigned char* aob, const unsigned char* mask, int numberOfBytes);
	bool IsInTextSection(const void* addr) const;
};
