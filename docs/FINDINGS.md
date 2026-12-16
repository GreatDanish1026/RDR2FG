# RDR2FG findings

Red Dead Redemption 2, Steam build (RDR2.exe 89,562,608 bytes, 2026-12-16 install). RAGE, DX12 or Vulkan.

## Game side

- RDR2.exe links NVIDIA NGX statically and **exports** `NVSDK_NGX_D3D12_*` / `NVSDK_NGX_VULKAN_*`
  (AllocateParameters, CreateFeature, EvaluateFeature(_C), GetParameters, ReleaseFeature, ...). No Streamline,
  no DLSS-G anywhere in the exe.
- The exe's first `.text` (0x1000, 0x32d7000 bytes) has entropy 8.0: encrypted on disk, unpacked at run time
  by the second `.text` (0x6033000). So hooks inside the exe go in only after start-up (device creation),
  and run-time integrity checks are a risk. The driver's `_nvngx.dll` exports the same D3D12 entry points,
  so the probe hooks those instead (DLL load notification); `HookExe=1` in ReShade.ini `[RDR2FG]` also hooks the exe.
- Imports FSR 2 (`ffx_fsr2_api_*`), `NvLowLatencyVk.dll` (Reflex on Vulkan), `amd_ags_x64.dll`.
- User settings (`OneDrive\Documents\Rockstar Games\Red Dead Redemption 2\Settings\system.xml`): DX12,
  3840x2160, DLSS (`dlssIndex 3`), Reflex on, HDR on (peak 3700), V-Sync off, triple buffered.
- Mods already in the folder: ScriptHookRDR2 V2 (`dinput8.dll` ASI loader), Lenny's Mod Loader, vfs.asi,
  several .asi scripts. ReShade 6.9.0 added as `dxgi.dll` by `build.ps1 -Install`.

## Open questions for the probe (0.0.1)

1. Do the game's DLSS calls reach `_nvngx.dll`'s exports? (log: `NGX EvaluateFeature`, caller module)
2. DLSS inputs: depth format and whether inverted, motion vector format/scale and low-res/jittered flags,
   exposure, HDR flag, whether the colour input is pre-tonemap (then the UI-free final frame is far later).
3. Swapchain: format and colour space in HDR (Streamline wants rgb10a2 PQ or rgba16f scRGB).
4. Where the HUD starts drawing on the back buffer (F10 capture, after the DLSS EVALUATE line).
5. Which constant buffer carries the camera: the capture searches every root CBV for the frame's jitter.
