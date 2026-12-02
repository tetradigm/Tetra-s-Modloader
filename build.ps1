[CmdletBinding()]
param(
    [switch]$SkipTests
)

$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot

$vsBuildDir = 'C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build'
if (-not (Test-Path -LiteralPath $vsBuildDir)) {
    $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    if (Test-Path -LiteralPath $vswhere) {
        $inst = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
        if ($inst) {
            $vsBuildDir = Join-Path $inst 'VC\Auxiliary\Build'
        }
    }
}

$vcvars64 = Join-Path $vsBuildDir 'vcvars64.bat'
$vcvars86 = Join-Path $vsBuildDir 'vcvarsamd64_x86.bat'
if (-not (Test-Path -LiteralPath $vcvars64) -or -not (Test-Path -LiteralPath $vcvars86)) {
    throw "MSVC vcvars64.bat / vcvarsamd64_x86.bat not found under $vsBuildDir"
}

Write-Host "=== Step 1: Verifying clean-room workspace & generating universal proxy tables ==="
if (Test-Path -LiteralPath (Join-Path $root 'third_party')) {
    throw "third_party directory must not exist in clean-room build"
}
python (Join-Path $root 'tools\gen_proxy.py')
if ($LASTEXITCODE -ne 0) { throw "gen_proxy.py failed" }

$cppFiles = @(
    'src\logger.cpp',
    'src\proxy.cpp',
    'src\memory.cpp',
    'src\assembler.cpp',
    'src\expr.cpp',
    'src\file_redirect.cpp',
    'src\window_helper.cpp',
    'src\ui_engine.cpp',
    'src\ui_backends.cpp',
    'src\ui_model.cpp',
    'src\gui_overlay.cpp',
    'src\mod_manager.cpp'
) | ForEach-Object { "`"$root\$_`"" }
$cppList = $cppFiles -join ' '

function Invoke-ArchBuild([string]$arch, [string]$vcvars, [string]$masmExe, [string]$masmFlags, [string]$linkExtra) {
    Write-Host "=== Step 2 ($arch): Building dist\$arch\version.dll ==="
    $objDir = Join-Path $root "build\$arch"
    $distArchDir = Join-Path $root "dist\$arch"
    New-Item -ItemType Directory -Path $objDir -Force | Out-Null
    New-Item -ItemType Directory -Path $distArchDir -Force | Out-Null

    $proxyAsm = Join-Path $root "src\generated\proxy_exports_$arch.asm"
    $bridgeAsm = Join-Path $root "src\asm\hook_bridge_$arch.asm"
    $defFile = Join-Path $root "src\generated\proxy_$arch.def"
    $outDll = Join-Path $distArchDir "version.dll"

    $incFlags = "/I`"$root\src`""

    $cmd = @(
        "`"$vcvars`" >nul",
        "$masmExe /nologo /c $masmFlags /Fo`"$objDir\proxy_exports.obj`" `"$proxyAsm`"",
        "$masmExe /nologo /c $masmFlags /Fo`"$objDir\hook_bridge.obj`" `"$bridgeAsm`"",
        "cl /nologo /std:c++17 /O2 /W4 /WX /EHsc /MT /D_CRT_SECURE_NO_WARNINGS $incFlags /c $cppList /Fo`"$objDir\\`"",
        "link /nologo /DLL /OUT:`"$outDll`" /DEF:`"$defFile`" $linkExtra `"$objDir\*.obj`" user32.lib gdi32.lib shell32.lib dwmapi.lib"
    ) -join ' && '

    cmd /c $cmd
    if ($LASTEXITCODE -ne 0) { throw "Build failed for $arch" }

    # Clean .lib/.exp from dist folder
    Remove-Item -Force -ErrorAction SilentlyContinue (Join-Path $distArchDir 'version.lib'), (Join-Path $distArchDir 'version.exp')

    # Verify exports & zero static graphics DLL imports using dumpbin
    $verifyExpCmd = "`"$vcvars`" >nul && dumpbin /exports `"$outDll`""
    $exportsOut = cmd /c $verifyExpCmd | Out-String
    foreach ($req in @('GetFileVersionInfoW', 'DirectInput8Create', 'XInputGetState', 'CreateDXGIFactory1', 'timeGetTime', 'DirectSoundCreate8', 'AlphaBlend')) {
        if ($exportsOut -notmatch "\b$req\b") {
            throw "Missing required export '$req' in $outDll"
        }
    }
    if ($exportsOut -match "\bDllMain\b") {
        throw "DllMain must NOT be exported in $outDll"
    }
    if ($exportsOut -notmatch "100\s+[0-9A-Fa-f]+\s+\[NONAME\]") {
        throw "Ordinal 100 [NONAME] missing in $outDll"
    }
    $verifyImpCmd = "`"$vcvars`" >nul && dumpbin /imports `"$outDll`""
    $importsOut = cmd /c $verifyImpCmd | Out-String
    foreach ($forbidden in @('d3d11\.dll', 'dxgi\.dll', 'd3d9\.dll', 'opengl32\.dll', 'd3dcompiler')) {
        if ($importsOut -match "(?i)$forbidden") {
            throw "Forbidden static graphics import matching '$forbidden' found in $outDll"
        }
    }
    Write-Host "Verified exports and zero static graphics imports in $outDll"
}

Invoke-ArchBuild -arch 'x64' -vcvars $vcvars64 -masmExe 'ml64.exe' -masmFlags '' -linkExtra ''
Invoke-ArchBuild -arch 'x86' -vcvars $vcvars86 -masmExe 'ml.exe' -masmFlags '/coff' -linkExtra '/SAFESEH:NO'

New-Item -ItemType Directory -Path (Join-Path $root 'dist\mods\files') -Force | Out-Null

if (-not $SkipTests) {
    function Run-ArchTest([string]$arch, [string]$vcvars) {
        Write-Host "=== Step 3 ($arch): Building and running test_game.exe ==="
        $testDir = Join-Path $root "tests\run_$arch"
        if (Test-Path -LiteralPath $testDir) {
            Remove-Item -Recurse -Force -LiteralPath $testDir
        }
        New-Item -ItemType Directory -Path (Join-Path $testDir 'mods\files\data') -Force | Out-Null

        $testSrc = Join-Path $root 'tests\test_game.cpp'
        $testExe = Join-Path $testDir 'test_game.exe'
        $cmd = "`"$vcvars`" >nul && cl /nologo /std:c++17 /O2 /W4 /EHsc /MT `"$testSrc`" /Fe:`"$testExe`" /Fo`"$testDir\\`""
        cmd /c $cmd
        if ($LASTEXITCODE -ne 0) { throw "Failed building test_game.exe for $arch" }
        Remove-Item -Force -ErrorAction SilentlyContinue (Join-Path $testDir 'test_game.obj'), (Join-Path $testDir 'test_game.lib'), (Join-Path $testDir 'test_game.exp')

        Copy-Item -LiteralPath (Join-Path $root "dist\$arch\version.dll") -Destination (Join-Path $testDir 'version.dll') -Force

        # Write test modloader.ini with AutoReloadOnSave=1 and LogLevel=2
        @"
[Loader]
Enabled=1
ModsDir=mods
LooseFilesDir=mods\files
LooseFileOverride=1
LogLevel=2
DebugConsole=0
AutoReloadOnSave=1
InstallCrashLogger=1
TraceFileOpens=0
EnableGui=1
GuiBackend=dx11
ToggleGuiKey=F10
ShowGuiOnStartup=1
"@ | Set-Content -LiteralPath (Join-Path $testDir 'modloader.ini') -Encoding ASCII

        Copy-Item -LiteralPath (Join-Path $root 'tests\test_mods\01_suite.txt') -Destination (Join-Path $testDir 'mods\01_suite.txt') -Force
        Copy-Item -LiteralPath (Join-Path $root "tests\test_mods\02_codecave_$arch.txt") -Destination (Join-Path $testDir 'mods\02_codecave.txt') -Force
        "MODDED_ASSET_OK" | Set-Content -LiteralPath (Join-Path $testDir 'mods\files\data\test_override.txt') -Encoding ASCII -NoNewline

        & $testExe
        if ($LASTEXITCODE -ne 0) {
            Write-Host "--- modloader.log ($arch) ---"
            Get-Content -LiteralPath (Join-Path $testDir 'modloader.log') -ErrorAction SilentlyContinue | Write-Host
            throw "test_game.exe failed for $arch (exit code $LASTEXITCODE)"
        }
        Remove-Item -Recurse -Force -ErrorAction SilentlyContinue -LiteralPath $testDir

        # Secondary check (BUG-9): empty mods\files and no [FileRedirect] must NOT install Win32 file hooks
        $noRedirDir = Join-Path $root "tests\run_noredir_$arch"
        if (Test-Path -LiteralPath $noRedirDir) {
            Remove-Item -Recurse -Force -LiteralPath $noRedirDir
        }
        New-Item -ItemType Directory -Path (Join-Path $noRedirDir 'mods\files') -Force | Out-Null
        $cmd2 = "`"$vcvars`" >nul && cl /nologo /std:c++17 /O2 /W4 /EHsc /MT `"$testSrc`" /Fe:`"$(Join-Path $noRedirDir 'test_game.exe')`" /Fo`"$noRedirDir\\`""
        cmd /c $cmd2
        if ($LASTEXITCODE -ne 0) { throw "Failed building no-redirect test_game.exe for $arch" }
        Remove-Item -Force -ErrorAction SilentlyContinue (Join-Path $noRedirDir 'test_game.obj'), (Join-Path $noRedirDir 'test_game.lib'), (Join-Path $noRedirDir 'test_game.exp')
        Copy-Item -LiteralPath (Join-Path $root "dist\$arch\version.dll") -Destination (Join-Path $noRedirDir 'version.dll') -Force
        @"
[Loader]
Enabled=1
ModsDir=mods
LooseFilesDir=mods\files
LooseFileOverride=1
LogLevel=2
TraceFileOpens=0
EnableGui=0
"@ | Set-Content -LiteralPath (Join-Path $noRedirDir 'modloader.ini') -Encoding ASCII
        & (Join-Path $noRedirDir 'test_game.exe') --no-redirect-check
        if ($LASTEXITCODE -ne 0) {
            Write-Host "--- modloader.log (no-redirect $arch) ---"
            Get-Content -LiteralPath (Join-Path $noRedirDir 'modloader.log') -ErrorAction SilentlyContinue | Write-Host
            throw "test_game.exe --no-redirect-check failed for $arch (exit code $LASTEXITCODE)"
        }
        Remove-Item -Recurse -Force -ErrorAction SilentlyContinue -LiteralPath $noRedirDir
    }

    Run-ArchTest -arch 'x64' -vcvars $vcvars64
    Run-ArchTest -arch 'x86' -vcvars $vcvars86
}

Write-Host "=== ALL BUILDS AND TESTS SUCCEEDED ==="
