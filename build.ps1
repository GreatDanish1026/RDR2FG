# Builds bin\RDR2FG.addon64 with MSVC (Visual Studio 2022+ with C++ tools).
# MSVC is required: ReShade is built with it, and MinGW returns API structs differently.
# Usage: .\build.ps1 [-Install] [-GameBin <folder of RDR2.exe>]
#   -Install  copies the add-on next to RDR2.exe (game closed). When the folder has no ReShade yet,
#             also installs ReShade 6.9.0 with add-on support as dxgi.dll (copied from -ReShadeDll)
#             and a starter ReShade.ini.
param(
    [switch]$Install,
    [string]$GameBin = "E:\SteamLibrary\steamapps\common\Red Dead Redemption 2",
    [string]$ReShadeDll = "E:\SteamLibrary\steamapps\common\Devil May Cry 5\dxgi.dll"
)
$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot
$exe = "RDR2.exe"

# Windows folders only on PATH: some PATH entries (Steam DSX's "(x86)") break vcvars64.bat.
$env:PATH = "$env:SystemRoot\system32;$env:SystemRoot;$env:SystemRoot\System32\Wbem;$env:SystemRoot\System32\WindowsPowerShell\v1.0"
$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$env:PATH = "$(Split-Path $vswhere);$env:PATH"  # vcvars64.bat runs vswhere by name
$vs = & $vswhere -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vs) { throw "Visual Studio with the C++ x64 tools not found." }
$vcvars = Join-Path $vs "VC\Auxiliary\Build\vcvars64.bat"

$obj = "$root\bin\obj"
New-Item -ItemType Directory -Force $obj | Out-Null
$addon = "$root\bin\RDR2FG.addon64"

$mh = "$root\third_party\minhook\src"
$minhook = "`"$mh\buffer.c`" `"$mh\hook.c`" `"$mh\trampoline.c`" `"$mh\hde\hde64.c`""

# ReShade add-on headers in third_party\reshade match ReShade 6.8.0 (6.9.0 loads them).
$cmd = @(
    "call `"$vcvars`" >nul",
    ("cl /nologo /std:c++17 /O2 /EHsc /MT /W3 /D_CRT_SECURE_NO_WARNINGS /DNOMINMAX " +
     "/I `"$root\third_party\imgui`" /I `"$root\third_party\reshade\include`" /I `"$root\third_party\dlss\include`" /I `"$root\third_party\minhook\include`" " +
     "/Fo`"$obj\\`" `"$root\src\main.cpp`" `"$root\src\ngx.cpp`" `"$root\third_party\reshade\utils\descriptor_tracking.cpp`" $minhook user32.lib advapi32.lib " +
     "/link /DLL /OUT:`"$addon`" /PDB:`"$obj\RDR2FG.pdb`" /DEBUG")
) -join " && "
cmd /c $cmd
if ($LASTEXITCODE) { throw "build failed" }
Write-Host "Built $addon"

if ($Install) {
    if (-not (Test-Path "$GameBin\$exe")) { throw "$exe not found in $GameBin (pass -GameBin)" }
    if (Get-Process RDR2 -ErrorAction SilentlyContinue) { throw "Close the game first." }
    Copy-Item $addon $GameBin -Force
    Write-Host "Installed $addon to $GameBin"
    if (-not (Test-Path "$GameBin\dxgi.dll")) {
        if (-not (Test-Path $ReShadeDll)) { throw "ReShade not found at $ReShadeDll (pass -ReShadeDll)" }
        Copy-Item $ReShadeDll "$GameBin\dxgi.dll"
        Write-Host "Installed ReShade $((Get-Item $ReShadeDll).VersionInfo.FileVersion) as dxgi.dll"
    }
    if (-not (Test-Path "$GameBin\ReShade.ini")) {
        $ini = @(
            "[ADDON]",
            "DisabledAddons=Generic Depth,Effect Runtime Sync",
            "",
            "[GENERAL]",
            "EffectSearchPaths=.\",
            "TextureSearchPaths=.\",
            "PresetPath=.\ReShadePreset.ini",
            "",
            "[INPUT]",
            "KeyOverlay=36,0,0,0",
            "",
            "[RDR2FG]",
            "HookExe=0"
        )
        Set-Content -Path "$GameBin\ReShade.ini" -Value $ini -Encoding ascii
        Write-Host "Wrote a starter ReShade.ini (overlay on Home)"
    }
}
