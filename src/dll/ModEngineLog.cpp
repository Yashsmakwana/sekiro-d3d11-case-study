#include "ModEngineLog.h"
#include <stdio.h>
#include <stdarg.h>
#include <wchar.h>
#include <mutex>

static std::mutex gLogMutex;
static HANDLE gLogFile = INVALID_HANDLE_VALUE;
static bool gConsole = false;
static bool gEcho = false;

bool gDebugLog = true;

static void ResolveLogPath(wchar_t* out, size_t cap, const wchar_t* filename)
{
	wchar_t exe[MAX_PATH] = { 0 };
	DWORD n = GetModuleFileNameW(NULL, exe, MAX_PATH);
	if (n == 0 || n >= MAX_PATH)
	{
		wcsncpy(out, filename, cap - 1);
		out[cap - 1] = L'\0';
		return;
	}
	wchar_t* slash = wcsrchr(exe, L'\\');
	if (slash)
		slash[1] = L'\0';
	else
		exe[0] = L'\0';
	_snwprintf(out, cap - 1, L"%ls%ls", exe, filename);
	out[cap - 1] = L'\0';
}

void MELogInit()
{
	if (gLogFile != INVALID_HANDLE_VALUE)
		return;

	wchar_t path[MAX_PATH] = { 0 };
	ResolveLogPath(path, MAX_PATH, L"modengine_load.log");

	gLogFile = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
		nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);

	gEcho = (GetPrivateProfileIntW(L"debug", L"showDebugLog", 0, L".\\modengine.ini") == 1);
	gDebugLog = gEcho;

	const bool wantConsole =
		(GetPrivateProfileIntW(L"debug", L"showConsole", 0, L".\\modengine.ini") == 1);

	if (wantConsole && GetConsoleWindow() == NULL)
		AllocConsole();

	if (GetConsoleWindow() != NULL)
	{
		freopen("CONOUT$", "w", stdout);
		freopen("CONOUT$", "w", stderr);
		gConsole = true;
	}
}

void MELogRaw(const wchar_t* line)
{
	if (gConsole)
	{
		fwprintf(stdout, L"%ls\r\n", line);
		fflush(stdout);
	}

	if (gLogFile == INVALID_HANDLE_VALUE)
		return;

	std::lock_guard<std::mutex> lock(gLogMutex);
	DWORD written = 0;

	char utf8[2048];
	int n = WideCharToMultiByte(CP_UTF8, 0, line, -1, utf8, sizeof(utf8) - 2, nullptr, nullptr);
	if (n <= 0)
		return;
	utf8[n - 1] = '\r';
	utf8[n] = '\n';

	SetFilePointer(gLogFile, 0, nullptr, FILE_END);
	WriteFile(gLogFile, utf8, (DWORD)(n + 1), &written, nullptr);
	FlushFileBuffers(gLogFile);
}

void MELog(const wchar_t* fmt, ...)
{
	wchar_t buf[2048];
	va_list args;
	va_start(args, fmt);
	vsnwprintf(buf, sizeof(buf) / sizeof(buf[0]) - 1, fmt, args);
	va_end(args);
	buf[sizeof(buf) / sizeof(buf[0]) - 1] = L'\0';
	MELogRaw(buf);
}

void MELogRawCrashLockFree(const wchar_t* line)
{
	if (!line || gLogFile == INVALID_HANDLE_VALUE)
		return;
	DWORD written = 0;
	char utf8[2048];
	int n = WideCharToMultiByte(CP_UTF8, 0, line, -1, utf8, sizeof(utf8) - 2, nullptr, nullptr);
	if (n <= 0)
		return;
	utf8[n - 1] = '\r';
	utf8[n] = '\n';
	SetFilePointer(gLogFile, 0, nullptr, FILE_END);
	WriteFile(gLogFile, utf8, (DWORD)(n + 1), &written, nullptr);
}

void MELogClose()
{
	if (gLogFile != INVALID_HANDLE_VALUE)
	{
		CloseHandle(gLogFile);
		gLogFile = INVALID_HANDLE_VALUE;
	}
}
