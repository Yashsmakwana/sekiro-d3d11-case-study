<#
.SYNOPSIS
  Reproducible staging build for Sekiro dinput8.dll (NEVER overwrites deployed or working DLL).
.DESCRIPTION
  Compiles all C/C++ translation units into a separate staging directory using pinned MinGW-w64 GCC 16.1.0
  flags matching the previously used build command, generates a SHA256 build manifest, and compares the
  staged DLL hash against the archived/deployed v2.1 binary.
#>
param(
    [string]$StagingDir = (Join-Path $PSScriptRoot 'staging'),
    [string]$DeployedDll = '<GAME_DIR>\dinput8.dll',
    [switch]$ReuseExistingObj,
    [switch]$Deterministic
)

$ErrorActionPreference = 'Stop'

$Gpp = 'D:\Projects\mingw64\mingw64\bin\g++.exe'
$Gcc = 'D:\Projects\mingw64\mingw64\bin\gcc.exe'
$Objdump = 'D:\Projects\mingw64\mingw64\bin\objdump.exe'

if (-not (Test-Path $Gpp)) { throw "Missing pinned compiler: $Gpp" }
if (-not (Test-Path $Gcc)) { throw "Missing pinned C compiler: $Gcc" }

$CppFlags = @('-O2', '-Wall', '-Wno-unknown-pragmas', '-std=c++17', '-DUNICODE', '-D_UNICODE')
$CFlags   = @('-O2', '-Wall')
$IncFlags = @('-I.', '-IMinHook/include', '-Idinput8')
$LdFlags  = @('-shared', '-static', '-static-libgcc', '-static-libstdc++')
$LdLibs   = if ($Deterministic) {
    @('-lshlwapi', '-lwinmm', '-luser32', '-Wl,--enable-stdcall-fixup,--disable-auto-image-base,--image-base,0x243500000,--no-insert-timestamp,--dynamicbase,--high-entropy-va')
} else {
    @('-lshlwapi', '-lwinmm', '-luser32', '-Wl,--enable-stdcall-fixup')
}

$ObjDir = Join-Path $StagingDir 'obj'
New-Item -ItemType Directory -Force -Path $ObjDir | Out-Null
$OutDll = Join-Path $StagingDir 'dinput8.dll'

Push-Location $PSScriptRoot
try {
    $cppSources = @(
        'AOBScanner.cpp',
        'Game.cpp',
        'ModEngineLog.cpp',
        'ModLoader.cpp',
        'PerfHooks.cpp',
        'dllmain.cpp',
        'dinput8/dinputWrapper.cpp'
    )
    $cSources = @(
        'MinHook/src/buffer.c',
        'MinHook/src/hook.c',
        'MinHook/src/trampoline.c',
        'MinHook/src/HDE/hde64.c'
    )

    $builtObjs = @()
    if ($ReuseExistingObj) {
        $existingObjDir = Join-Path $PSScriptRoot 'obj'
        foreach ($src in ($cppSources + $cSources)) {
            $name = [System.IO.Path]::GetFileNameWithoutExtension($src) + '.o'
            $dstO = Join-Path $ObjDir $name
            if ($src -in @('PerfHooks.cpp', 'dllmain.cpp')) {
                & $Gpp @CppFlags @IncFlags -c $src -o $dstO
                if ($LASTEXITCODE -ne 0) { throw "Compile failed: $src" }
            } else {
                Copy-Item (Join-Path $existingObjDir $name) $dstO -Force
            }
            $builtObjs += $dstO
        }
    } else {
        foreach ($src in $cppSources) {
            $name = [System.IO.Path]::GetFileNameWithoutExtension($src) + '.o'
            $dstO = Join-Path $ObjDir $name
            & $Gpp @CppFlags @IncFlags -c $src -o $dstO
            if ($LASTEXITCODE -ne 0) { throw "Compile failed: $src" }
            $builtObjs += $dstO
        }
        foreach ($src in $cSources) {
            $name = [System.IO.Path]::GetFileNameWithoutExtension($src) + '.o'
            $dstO = Join-Path $ObjDir $name
            & $Gcc @CFlags '-IMinHook/include' -c $src -o $dstO
            if ($LASTEXITCODE -ne 0) { throw "Compile failed: $src" }
            $builtObjs += $dstO
        }
    }

    # Explicit deterministic object order (matches sorted Get-ChildItem obj/*.o order)
    $orderedObjs = $builtObjs | Sort-Object { [System.IO.Path]::GetFileName($_) }
    & $Gpp @LdFlags -o $OutDll @orderedObjs 'dinput8/dinput8.def' @LdLibs
    if ($LASTEXITCODE -ne 0) { throw "Link failed" }

    $stagedItem = Get-Item $OutDll
    $stagedHash = (Get-FileHash $OutDll -Algorithm SHA256).Hash
    $deployedHash = if (Test-Path $DeployedDll) { (Get-FileHash $DeployedDll -Algorithm SHA256).Hash } else { $null }
    $deployedLen = if (Test-Path $DeployedDll) { (Get-Item $DeployedDll).Length } else { $null }

    $imports = @(& $Objdump -p $OutDll | Select-String 'DLL Name:' | ForEach-Object { $_.Line.Trim() })
    $gppVer = (& $Gpp --version | Select-Object -First 1)
    $gccVer = (& $Gcc --version | Select-Object -First 1)

    $sourceHashes = [ordered]@{}
    Get-ChildItem -File -Recurse | Where-Object {
        $_.FullName -notmatch '\\(\.git|obj|staging)\\' -and $_.Extension -in @('.cpp', '.c', '.h', '.def')
    } | Sort-Object FullName | ForEach-Object {
        $rel = $_.FullName.Substring($PSScriptRoot.Length + 1).Replace('\', '/')
        $sourceHashes[$rel] = (Get-FileHash $_.FullName -Algorithm SHA256).Hash
    }

    $objHashes = [ordered]@{}
    foreach ($o in $orderedObjs) {
        $objHashes[(Split-Path $o -Leaf)] = (Get-FileHash $o -Algorithm SHA256).Hash
    }

    $manifest = [ordered]@{
        schema_version = 1
        built_at_utc = (Get-Date).ToUniversalTime().ToString('o')
        mode = if ($ReuseExistingObj) { 'incremental_reuse_obj' } else { 'clean_full_rebuild' }
        deterministic_link = [bool]$Deterministic
        compiler = [ordered]@{
            gpp_path = $Gpp
            gpp_version = $gppVer
            gcc_path = $Gcc
            gcc_version = $gccVer
        }
        flags = [ordered]@{
            cpp_flags = $CppFlags
            c_flags = $CFlags
            include_flags = $IncFlags
            ld_flags = $LdFlags
            ld_libs = $LdLibs
            def_file = 'dinput8/dinput8.def'
        }
        staged_dll = [ordered]@{
            path = $OutDll
            length = $stagedItem.Length
            sha256 = $stagedHash
            imports = $imports
        }
        deployed_dll_comparison = [ordered]@{
            path = $DeployedDll
            length = $deployedLen
            sha256 = $deployedHash
            sha256_match = ($stagedHash -eq $deployedHash)
        }
        missing_historical_artifacts = @(
            'dinput8.dll v2 (884,495 bytes) is NOT present on disk and has NOT been recovered.'
        )
        object_sha256 = $objHashes
        source_sha256 = $sourceHashes
    }

    $manifestPath = Join-Path $StagingDir 'build_manifest.json'
    $manifest | ConvertTo-Json -Depth 6 | Set-Content -Path $manifestPath -Encoding UTF8

    Write-Output "STAGED_DLL=$OutDll ($($stagedItem.Length) B) SHA256=$stagedHash"
    Write-Output "DEPLOYED_DLL=$DeployedDll ($deployedLen B) SHA256=$deployedHash"
    Write-Output "SHA256_MATCH=$($stagedHash -eq $deployedHash)"
    Write-Output "MANIFEST=$manifestPath"
} finally {
    Pop-Location
}
