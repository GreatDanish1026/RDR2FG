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

## Probe 0.0.1 run (2026-12-16, 4K HDR, DLSS Quality, RTX 5080, driver 621.47)

- Hooks on `_nvngx.dll`'s exports work: the game's calls come from RDR2.exe+0x2e9c900 (Evaluate),
  +0x2e9cd0e (Create), +0x2e9d013 (Init_Ext, app id 101616311, SDK 0x14). The game's NGX init also loads the
  driver store's `nvngx_dlssg.dll` (driver probing). Init takes ~2.5 s.
- DLSS feature: handle 1, created at first level load (~70 s), 2227x1253 -> 3840x2160 (Quality),
  flags 0x2b = IsHDR | MVLowRes | DepthInverted (no MVJittered, no AutoExposure).
- Inputs: colour rgba16f (linear HDR, pre-tonemap), output rgba16f 4K, depth r32g8x24_typeless (d32s8,
  inverted), motion rg16f at render res with MV scale 1,1 (pixels), exposure 1x1 r32f, bias mask r8unorm
  (the game clears it then draws one pass into it right before DLSS), no transparency mask, pre-exposure 1,
  sharpness 0, FrameTimeDelta not set (0).
- Jitter: 23-entry Halton(2,3) sequence (x = -0.25, 0.25, -0.375, ...; y in sixths/ninths ...), in pixels.
- Swapchain: 3840x2160 rgb10a2unorm (fmt 24), 3 buffers, flip discard (4), flags 0x2, borderless,
  colour space HDR10 ST.2084. Streamline DLSS-G takes this as is (no scRGB wrapper needed, unlike Callisto).
- RAGE binds no root CBVs (no push_descriptors at all): constant buffers are in descriptor tables.
- One graphics queue only (no async compute seen in the capture).

### Frame after DLSS (capture 1)

1. DLSS EVALUATE -> `#e0e5d` 4K rgba16f.
2. Post FX: exposure/bloom pyramid (cs8f9b2fe8, cs5e5ef46a, psad96643a, ps07e5230c), lens/flare,
   indirect compute passes, colour-grading LUTs (256x16), into 4K rgba16f `#e11f3`, then psa8b56269 ->
   4K r11g11b10f `#e2ba6`, then **ps1af8e6ca -> 4K r11g11b10f `#dfc6f`** (final scene colour, no HUD).
3. HUD list: minimap into 512x512 rgba8, then HUD draws (psdb97b695, ps791b30da, ps273a4e80, psea6d827e,
   ps032611c7, ...) straight onto `#dfc6f` with a 4K d32s8 `#a14d0`.
4. ps8405e2ef: `#dfc6f` -> back buffer (rgb10a2 PQ), full screen. Then ReShade's overlay, present.

So the HUD-less frame for DLSS-G = `#dfc6f` right after ps1af8e6ca, run through ps8405e2ef's encode
(dumped by 0.0.2 as RDR2FG-ps8405e2ef-ps.bin) to match the back buffer.

## Open questions for the probe (0.0.1)

1. Do the game's DLSS calls reach `_nvngx.dll`'s exports? (log: `NGX EvaluateFeature`, caller module)
2. DLSS inputs: depth format and whether inverted, motion vector format/scale and low-res/jittered flags,
   exposure, HDR flag, whether the colour input is pre-tonemap (then the UI-free final frame is far later).
3. Swapchain: format and colour space in HDR (Streamline wants rgb10a2 PQ or rgba16f scRGB).
4. Where the HUD starts drawing on the back buffer (F10 capture, after the DLSS EVALUATE line).
5. Which constant buffer carries the camera: the capture searches every root CBV for the frame's jitter.
