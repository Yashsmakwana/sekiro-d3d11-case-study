#pragma once
#include <windows.h>
#include "UpscalerConfig.h"

void ApplyStutterFix(bool enabled);
void ApplyNoLogoPatch(bool enabled);
void ApplyProcessTuning(bool highPriority, bool pinHybridCpuSets);
void ApplyD3D11NullViewCrashFix();
void ConfigureUpscaler(const UpscalerConfig& cfg);
void ApplyCustomWindowedResPatch();
void InstallEarlyDXGIHooks(bool useFlipModel);
void HookDXGIPresentAsync(bool forceNoVSyncCliff, double targetFps, bool logTelemetry, bool useFlipModel);
void LogCrashForensics(EXCEPTION_POINTERS* ep);
bool IsCrashInProgress();
void ShutdownPerfHooks(bool processTerminating = false);
