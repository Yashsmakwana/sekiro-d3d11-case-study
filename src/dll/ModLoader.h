#pragma once
#include "MinHook/include/MinHook.h"
#include <windows.h>

BOOL HookModLoader(bool loadUXMFiles, bool useModOverride, bool cachePaths, const wchar_t *modOverrideDirectory);
HANDLE CreateFileW_BypassHook(LPCWSTR lpFileName, DWORD dwDesiredAccess, DWORD dwShareMode,
	LPSECURITY_ATTRIBUTES lpSecurityAttributes, DWORD dwCreationDisposition, DWORD dwFlagsAndAttributes,
	HANDLE hTemplateFile);

typedef struct
{
	wchar_t *string;
	void *unk;
	UINT64 length;
	UINT64 capacity;
} DLString;

typedef struct
{
	void *breaking;
	DLString string;
} SekiroString;

extern "C" DWORD64 ReplaceFileLoadPath(DLString *path);
