# Builds bin\RDR2FG.addon64 with MSVC (Visual Studio 2022+ with C++ tools).
# MSVC is required: ReShade is built with it, and MinGW returns API structs differently.
# Usage: .\build.ps1 [-Install] [-Package] [-GameBin <folder of RDR2.exe>]
#   -Package  makes bin\release\RDR2FG-<version>.zip (add-on, window-hold DLL, Streamline runtime).
#   -Install  copies the add-on next to RDR2.exe (game closed). With -InstallReShade and no dxgi.dll in
#             the folder, also installs ReShade with add-on support as dxgi.dll (copied from -ReShadeDll);
#             never by itself, since ReShade may be installed as a Vulkan layer instead
#             and a starter ReShade.ini.
param(
    [switch]$Install,
    [switch]$Package,
    [switch]$InstallReShade,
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
    # The HUD-less encode compute shader, embedded as src\hudless_cs.h (g_hudlessCS).
    "fxc /nologo /T cs_5_0 /E main /O3 /Fh `"$root\src\hudless_cs.h`" /Vn g_hudlessCS `"$root\src\hudless.hlsl`" >nul",
    ("cl /nologo /std:c++17 /O2 /EHsc /MT /W3 /D_CRT_SECURE_NO_WARNINGS /DNOMINMAX " +
     "/I `"$root\third_party\imgui`" /I `"$root\third_party\reshade\include`" /I `"$root\third_party\dlss\include`" /I `"$root\third_party\minhook\include`" /I `"$root\third_party\streamline\include`" /I `"$root\third_party\vulkan\include`" " +
     "/Fo`"$obj\\`" `"$root\src\main.cpp`" `"$root\src\ngx.cpp`" `"$root\src\framegen.cpp`" `"$root\src\vkprobe.cpp`" `"$root\src\vkfg.cpp`" `"$root\third_party\reshade\utils\descriptor_tracking.cpp`" $minhook user32.lib advapi32.lib ole32.lib shell32.lib d3d12.lib dxgi.lib " +
     "/link /DLL /OUT:`"$addon`" /PDB:`"$obj\RDR2FG.pdb`" /DEBUG")
) -join " && "
cmd /c $cmd
if ($LASTEXITCODE) { throw "build failed" }
Write-Host "Built $addon"

# RDR2FG-WindowHold.dll (src\windowhold.cpp): loaded by the add-on, never unloaded.
$hold = "$root\bin\RDR2FG-WindowHold.dll"
$holdObj = "$obj\hold"
New-Item -ItemType Directory -Force $holdObj | Out-Null
$cmd = @(
    "call `"$vcvars`" >nul",
    ("cl /nologo /std:c++17 /O2 /EHsc /MT /W3 /I `"$root\third_party\minhook\include`" " +
     "/Fo`"$holdObj\\`" `"$root\src\windowhold.cpp`" $minhook user32.lib " +
     "/link /DLL /OUT:`"$hold`" /PDB:`"$holdObj\RDR2FG-WindowHold.pdb`" /DEBUG")
) -join " && "
cmd /c $cmd
if ($LASTEXITCODE) { throw "build failed" }
Write-Host "Built $hold"

if ($Install) {
    if (-not (Test-Path "$GameBin\$exe")) { throw "$exe not found in $GameBin (pass -GameBin)" }
    if (Get-Process RDR2 -ErrorAction SilentlyContinue) { throw "Close the game first." }
    Copy-Item $addon $GameBin -Force
    Copy-Item $hold $GameBin -Force
    Write-Host "Installed $addon and $(Split-Path $hold -Leaf) to $GameBin"
    # NVIDIA's Streamline 2.14.16 runtime (frame generation) in RDR2's folder\streamline: bin\x64 of
    # NVIDIA's Streamline SDK release, copied to third_party\streamline\bin\x64 (not in the repository).
    $sl = "$root\third_party\streamline\bin\x64"
    $slFiles = "sl.interposer.dll", "sl.common.dll", "sl.dlss_g.dll", "sl.reflex.dll", "sl.pcl.dll", "nvngx_dlssg.dll"
    foreach ($f in $slFiles) { if (-not (Test-Path "$sl\$f")) { throw "$f not found in $sl (unzip NVIDIA's Streamline 2.14.16 release there)" } }
    New-Item -ItemType Directory -Force "$GameBin\streamline" | Out-Null
    foreach ($f in $slFiles) { Copy-Item "$sl\$f" "$GameBin\streamline" -Force }
    # Streamline starts NGX before the game does (it's started with the swapchain), with streamline\
    # as NGX's feature path; the game's DLSS then wasn't found next to the exe (CallistoDLSS). The
    # game's own nvngx_dlss.dll goes in streamline\ too, so the same DLSS version runs.
    Copy-Item "$GameBin\nvngx_dlss.dll" "$GameBin\streamline\nvngx_dlss.dll" -Force
    Copy-Item "$root\third_party\streamline\license.txt" "$GameBin\streamline\streamline.license.txt" -Force
    Copy-Item "$root\third_party\streamline\licenses\reflex.license.txt" "$GameBin\streamline" -Force
    Write-Host "Installed Streamline to $GameBin\streamline"
    if ($InstallReShade -and -not (Test-Path "$GameBin\dxgi.dll")) {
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
            "KeyOverlay=112,0,0,0",
            "",
            "[RDR2FG]",
            "FrameGenMode=1"
        )
        Set-Content -Path "$GameBin\ReShade.ini" -Value $ini -Encoding ascii
        Write-Host "Wrote a starter ReShade.ini (overlay on F1)"
    }
}

if ($Package) {
    $version = [regex]::Match((Get-Content "$root\src\version.h" -Raw), 'RD_VERSION "([^"]+)"').Groups[1].Value
    $name = "RDR2FG-$version"
    $stage = "$root\bin\release\$name"
    if (Test-Path $stage) { Remove-Item -Recurse -Force $stage }
    New-Item -ItemType Directory -Force "$stage\streamline" | Out-Null
    Copy-Item $addon, $hold, "$root\README.md", "$root\LICENSE", "$root\THIRD_PARTY_NOTICES.txt" $stage
    $sl = "$root\third_party\streamline\bin\x64"
    foreach ($f in "sl.interposer.dll", "sl.common.dll", "sl.dlss_g.dll", "sl.reflex.dll", "sl.pcl.dll", "nvngx_dlssg.dll") {
        Copy-Item "$sl\$f" "$stage\streamline"
    }
    Copy-Item "$root\third_party\streamline\license.txt" "$stage\streamline\streamline.license.txt"
    Copy-Item "$root\third_party\streamline\licenses\reflex.license.txt" "$stage\streamline"
    $zip = "$root\bin\release\$name.zip"
    if (Test-Path $zip) { Remove-Item -Force $zip }
    # Forward-slash entry names (Compress-Archive in PowerShell 5.1 writes backslashes).
    Add-Type -AssemblyName System.IO.Compression, System.IO.Compression.FileSystem
    $archive = [IO.Compression.ZipFile]::Open($zip, [IO.Compression.ZipArchiveMode]::Create)
    try {
        Get-ChildItem $stage -Recurse -File | ForEach-Object {
            $entry = $_.FullName.Substring($stage.Length + 1).Replace('\', '/')
            [void][IO.Compression.ZipFileExtensions]::CreateEntryFromFile($archive, $_.FullName, $entry,
                [IO.Compression.CompressionLevel]::Optimal)
        }
    } finally { $archive.Dispose() }
    Write-Host "Packaged $zip"
    Get-ChildItem $stage -Recurse -File | ForEach-Object {
        "{0,-40} {1,-14} {2,12:N0}" -f $_.FullName.Substring($stage.Length + 1), $_.VersionInfo.FileVersion, $_.Length
    }
}
