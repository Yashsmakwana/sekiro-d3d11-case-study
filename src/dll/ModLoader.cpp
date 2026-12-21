#include "ModLoader.h"
#include "Game.h"
#include "AOBScanner.h"
#include "ModEngineLog.h"
#include "PerfHooks.h"
#include <stdio.h>
#include <wchar.h>
#include <shlwapi.h>
#include <unordered_set>
#include <vector>
#include <string>
#include <mutex>
#include <shared_mutex>

bool logFileAccesses = false;

typedef void*(*VIRTUALTOARCHIVEPATH)(DLString*, UINT64, UINT64, DLString*, UINT64, UINT64);
typedef void*(*VIRTUALTOARCHIVEPATHSOTFS)(LPVOID, DLString*);
typedef void*(*FUCKSEKIRO)(SekiroString*, UINT64, UINT64, DLString*, UINT64, UINT64);
typedef HANDLE(WINAPI *CREATEFILEW)(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);

static VIRTUALTOARCHIVEPATH fpVirtualToArchivePath = NULL;
static VIRTUALTOARCHIVEPATHSOTFS fpVirtualToArchivePathSotfs = NULL;
static FUCKSEKIRO fpFuckSekiro = NULL;
static CREATEFILEW fpCreateFileW = NULL;

static std::unordered_set<std::wstring> overrideSet;
static std::unordered_set<std::wstring> archiveSet;
static std::shared_mutex gCacheMutex;

static std::unordered_set<std::wstring> gServedOverrides;
static std::mutex gServedMutex;
static LONG gOverrideHits = 0;
static LONG gOverrideMisses = 0;

static wchar_t gGameDir[MAX_PATH] = { 0 };
static int gGameDirLen = 0;
static const wchar_t* gModDir = NULL;
static bool gLoadUXMFiles = false;
static bool gUseModOverride = false;
static bool gCachePaths = false;

static void InitGameDir()
{
	if (gGameDirLen > 0) return;
	DWORD n = GetModuleFileNameW(NULL, gGameDir, MAX_PATH);
	if (n > 0 && n < MAX_PATH)
	{
		wchar_t* slash = wcsrchr(gGameDir, L'\\');
		if (slash) *slash = L'\0';
	}
	else
	{
		GetCurrentDirectoryW(MAX_PATH, gGameDir);
	}
	gGameDirLen = lstrlenW(gGameDir);
}

static long long FileSizeW(const wchar_t* path)
{
	WIN32_FILE_ATTRIBUTE_DATA fad;
	if (!GetFileAttributesExW(path, GetFileExInfoStandard, &fad))
		return -1;
	return ((LONGLONG)fad.nFileSizeHigh << 32) | (LONGLONG)fad.nFileSizeLow;
}

void* tVirtualToArchivePath(DLString *path, UINT64 p2, UINT64 p3, DLString *p4, UINT64 p5, UINT64 p6)
{
	void *res = fpVirtualToArchivePath(path, p2, p3, p4, p5, p6);
	return (void*)ReplaceFileLoadPath((DLString*)res);
}

void* tVirtualToArchivePathSotfs(LPVOID p1, DLString* path)
{
	ReplaceFileLoadPath((DLString*)path);
	return fpVirtualToArchivePathSotfs(p1, path);
}

void* tFuckSekiro(SekiroString *path, UINT64 p2, UINT64 p3, DLString *p4, UINT64 p5, UINT64 p6)
{
	void *res = fpFuckSekiro(path, p2, p3, p4, p5, p6);
	if (res != NULL)
	{
		return ((char*)ReplaceFileLoadPath(&((SekiroString*)res)->string)) - 8;
	}
	return res;
}

static wchar_t* FindOverrideFile(const wchar_t *fullPath, const wchar_t *gamePath)
{
	int modDirLen = lstrlenW(gModDir);
	int fullPathLen = lstrlenW(fullPath);
	int gamePathLen = lstrlenW(gamePath);
	wchar_t *searchPath = (wchar_t*)malloc((modDirLen + fullPathLen + 4) * sizeof(wchar_t));
	if (searchPath == NULL)
		return NULL;

	int prefixLen = fullPathLen - gamePathLen;
	if (prefixLen < 0) { free(searchPath); return NULL; }

	wmemcpy(searchPath, fullPath, prefixLen);
	wmemcpy(searchPath + prefixLen, gModDir, modDirLen);
	wmemcpy(searchPath + prefixLen + modDirLen, gamePath, gamePathLen + 1);

	if (GetFileAttributesW(searchPath) != INVALID_FILE_ATTRIBUTES)
		return searchPath;

	free(searchPath);
	return NULL;
}

HANDLE CreateFileW_BypassHook(LPCWSTR lpFileName, DWORD dwDesiredAccess, DWORD dwShareMode,
	LPSECURITY_ATTRIBUTES lpSecurityAttributes, DWORD dwCreationDisposition, DWORD dwFlagsAndAttributes,
	HANDLE hTemplateFile)
{
	if (fpCreateFileW)
		return fpCreateFileW(lpFileName, dwDesiredAccess, dwShareMode, lpSecurityAttributes,
			dwCreationDisposition, dwFlagsAndAttributes, hTemplateFile);
	return CreateFileW(lpFileName, dwDesiredAccess, dwShareMode, lpSecurityAttributes,
		dwCreationDisposition, dwFlagsAndAttributes, hTemplateFile);
}

HANDLE WINAPI tCreateFileW(LPCWSTR lpFileName, DWORD dwDesiredAccess, DWORD dwShareMode,
	LPSECURITY_ATTRIBUTES lpSecurityAttributes, DWORD dwCreationDisposition, DWORD dwFlagsAndAttributes,
	HANDLE hTemplateFile)
{
	static constexpr DWORD kWriteAccessMask =
		GENERIC_WRITE | GENERIC_ALL | FILE_WRITE_DATA | FILE_APPEND_DATA |
		FILE_WRITE_EA | FILE_WRITE_ATTRIBUTES | DELETE | WRITE_DAC | WRITE_OWNER;

	const bool isWriteOrMutate = ((dwDesiredAccess & kWriteAccessMask) != 0) ||
		(dwCreationDisposition != OPEN_EXISTING);

	if (!IsCrashInProgress() && !isWriteOrMutate && lpFileName != NULL && gGameDirLen > 0)
	{
		const wchar_t *gamepath = StrStrNIW(lpFileName, gGameDir, MAX_PATH);
		const int dirSlashIdx = gGameDirLen - 1;

		if (gamepath != NULL && dirSlashIdx > 0)
		{
			const wchar_t *gameDirSlash = wcsstr(&gamepath[dirSlashIdx], L"\\");
			if (gameDirSlash != NULL && gameDirSlash != lpFileName)
			{
				wchar_t* orpath = FindOverrideFile(lpFileName, gameDirSlash);
				if (orpath != NULL)
				{
					MELog(L"[FileHook] Overriding %ls -> %ls", lpFileName, orpath);
					HANDLE res = fpCreateFileW(orpath, dwDesiredAccess, dwShareMode, lpSecurityAttributes,
						dwCreationDisposition, dwFlagsAndAttributes, hTemplateFile);
					if (res == INVALID_HANDLE_VALUE && GetLastError() == ERROR_SHARING_VIOLATION)
					{
						Sleep(0);
						res = fpCreateFileW(orpath, dwDesiredAccess, dwShareMode, lpSecurityAttributes,
							dwCreationDisposition, dwFlagsAndAttributes, hTemplateFile);
					}
					free(orpath);
					if (res != INVALID_HANDLE_VALUE)
						return res;
				}
			}
		}
	}
	return fpCreateFileW(lpFileName, dwDesiredAccess, dwShareMode, lpSecurityAttributes, dwCreationDisposition,
		dwFlagsAndAttributes, hTemplateFile);
}

static bool CheckFile(DLString* path, int base)
{
	wchar_t working[MAX_PATH * 2] = { 0 };
	if (gDebugLog && logFileAccesses)
		MELog(L"[ArchiveHook] Intercepted archive path %ls", path->string);

	bool isOverridden = false;
	bool isArchived = false;
	if (gCachePaths)
	{
		std::shared_lock<std::shared_mutex> rlock(gCacheMutex);
		isOverridden = (overrideSet.find(path->string) != overrideSet.end());
		if (!isOverridden)
			isArchived = (archiveSet.find(path->string) != archiveSet.end());
	}

	bool overr = isOverridden;

	if (!isOverridden && !isArchived)
	{
		if (gUseModOverride && !gLoadUXMFiles)
			_snwprintf(working, MAX_PATH * 2 - 1, L"%ls%ls%ls", gGameDir, gModDir, &path->string[base]);
		else
			_snwprintf(working, MAX_PATH * 2 - 1, L"%ls%ls", gGameDir, &path->string[base]);

		for (int i = 0; working[i] != L'\0'; i++)
		{
			if (working[i] == L'/')
				working[i] = L'\\';
		}

		if (gDebugLog && logFileAccesses)
			MELog(L"[ArchiveHook] Looking for override file %ls", working);

		if (GetFileAttributesW(working) != INVALID_FILE_ATTRIBUTES)
		{
			overr = true;
			if (gCachePaths)
			{
				std::unique_lock<std::shared_mutex> wlock(gCacheMutex);
				overrideSet.insert(path->string);
			}

			long long sz = FileSizeW(working);
			bool firstTime = false;
			{
				std::lock_guard<std::mutex> lock(gServedMutex);
				firstTime = gServedOverrides.insert(std::wstring(working)).second;
				InterlockedIncrement(&gOverrideHits);
			}
			MELog(L"[OVERRIDE OK ] %ls", working);
			MELog(L"             -> served as \"%ls\" (%lld bytes)%ls",
				path->string, sz, firstTime ? L"" : L"  [repeat]");
		}
		else
		{
			if (gCachePaths)
			{
				std::unique_lock<std::shared_mutex> wlock(gCacheMutex);
				archiveSet.insert(path->string);
			}
			if (gDebugLog && logFileAccesses)
				InterlockedIncrement(&gOverrideMisses);
		}
	}
	return overr;
}

DWORD64 ReplaceFileLoadPath(DLString *path)
{
	if (!path || !path->string)
		return (DWORD64)path;

	if (path->capacity > 6 && path->length > 6)
	{
		if (path->string[0] == L'd' && path->string[1] == L'a' && path->string[2] == L't' && path->string[3] == L'a')
		{
			if (CheckFile(path, 6))
			{
				path->string[0] = L'.';
				for (int k = 1; k <= 5; k++) path->string[k] = L'/';
			}
			return (DWORD64)path;
		}
		if (path->capacity > 9 && path->length > 9 &&
			path->string[0] == L'g' && path->string[1] == L'a' && path->string[2] == L'm' && path->string[3] == L'e' &&
			path->string[4] == L'd' && path->string[5] == L'a' && path->string[6] == L't' && path->string[7] == L'a')
		{
			if (CheckFile(path, 9))
			{
				path->string[0] = L'.';
				for (int k = 1; k <= 8; k++) path->string[k] = L'/';
			}
			return (DWORD64)path;
		}
		if (path->capacity > 10 && path->length > 10 &&
			path->string[0] == L'g' && path->string[1] == L'a' && path->string[2] == L'm' && path->string[3] == L'e' && path->string[4] == L'_')
		{
			if (CheckFile(path, 10))
			{
				path->string[0] = L'.';
				for (int k = 1; k <= 9; k++) path->string[k] = L'/';
			}
			return (DWORD64)path;
		}
	}
	return (DWORD64)path;
}

static LPVOID GetArchiveFunctionAddress()
{
	DSGame game = GetGameType();
	if (game == GAME_SEKIRO)
	{
		unsigned short scanBytes[14] = {0x40, 0x55, 0x56, 0x41, 0x54, 0x41, 0x55, 0x48, 0x83, 0xec, 0x28, 0x4d, 0x8b, 0xe0};
		return AOBScanner::GetSingleton()->Scan(scanBytes, 14);
	}
	else if (game == GAME_DARKSOULS_3)
	{
		unsigned short scanBytes[14] = { 0x40, 0x53, 0x55, 0x56, 0x41, 0x54, 0x41, 0x56, 0x48, 0x83, 0xec, 0x20, 0x49, 0x8b };
		return AOBScanner::GetSingleton()->Scan(scanBytes, 14);
	}
	return NULL;
}

static void LogOverrideInventory()
{
	wchar_t root[MAX_PATH] = { 0 };
	_snwprintf(root, MAX_PATH - 1, L"%ls%ls", gGameDir, gModDir ? gModDir : L"\\mods");
	MELog(L"[INVENTORY] Scanning override directory: %ls", root);

	LONG cnt = 0;
	std::vector<std::wstring> subdirs;
	subdirs.push_back(root);
	while (!subdirs.empty())
	{
		std::wstring dir = subdirs.back();
		subdirs.pop_back();
		wchar_t p[MAX_PATH];
		_snwprintf(p, MAX_PATH - 1, L"%ls\\*", dir.c_str());
		WIN32_FIND_DATAW fd;
		HANDLE h = FindFirstFileW(p, &fd);
		if (h == INVALID_HANDLE_VALUE) continue;
		do
		{
			if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0)
				continue;
			wchar_t full[MAX_PATH];
			_snwprintf(full, MAX_PATH - 1, L"%ls\\%ls", dir.c_str(), fd.cFileName);
			if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
			{
				subdirs.push_back(full);
			}
			else
			{
				long long sz = ((LONGLONG)fd.nFileSizeHigh << 32) | (LONGLONG)fd.nFileSizeLow;
				cnt++;
				MELog(L"[INVENTORY]   ARCH %ls (%lld bytes)", full, sz);
			}
		} while (FindNextFileW(h, &fd));
		FindClose(h);
	}
	MELog(L"[INVENTORY] %ld file(s) available for override.", cnt);
}

BOOL HookModLoader(bool loadUXMFiles, bool useModOverride, bool cachePaths, const wchar_t *modOverrideDirectory)
{
	InitGameDir();
	gModDir = modOverrideDirectory;
	gLoadUXMFiles = loadUXMFiles;
	gUseModOverride = useModOverride && (modOverrideDirectory != NULL);
	gCachePaths = cachePaths;

	if (loadUXMFiles || useModOverride)
	{
		MELog(L"[ModEngine] Hooking archive loader functions (gameDir=%ls)", gGameDir);
		LPVOID hookAddress = GetArchiveFunctionAddress();
		if (hookAddress == NULL)
		{
			MELog(L"[ModEngine] AOB Scan for archive function failed");
			return FALSE;
		}
		MELog(L"[ModEngine] AOB scan hooking archive function at %p", hookAddress);

		if (GetGameType() == GAME_SEKIRO)
		{
			if (MH_CreateHook(hookAddress, (LPVOID)&tFuckSekiro, reinterpret_cast<LPVOID*>(&fpFuckSekiro)) != MH_OK)
				return FALSE;
			if (MH_EnableHook(hookAddress) != MH_OK)
				return FALSE;
		}
		else
		{
			if (MH_CreateHook(hookAddress, (LPVOID)&tVirtualToArchivePath, reinterpret_cast<LPVOID*>(&fpVirtualToArchivePath)) != MH_OK)
				return FALSE;
			if (MH_EnableHook(hookAddress) != MH_OK)
				return FALSE;
		}
	}

	if (gUseModOverride)
	{
		MELog(L"[ModEngine] Hooking CreateFileW");
		if (MH_CreateHookApi(L"kernel32", "CreateFileW", (LPVOID)&tCreateFileW, reinterpret_cast<LPVOID*>(&fpCreateFileW)) != MH_OK)
			return FALSE;
		if (MH_EnableHook((LPVOID)GetProcAddress(GetModuleHandleW(L"kernel32"), "CreateFileW")) != MH_OK)
			return FALSE;

		LogOverrideInventory();
	}

	return TRUE;
}
