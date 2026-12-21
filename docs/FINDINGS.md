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

## Probe 0.0.2 run (2026-12-16)

- 11,281 CBVs read over 3 frames, all from one 128 MB upload buffer (`#63bae`, a ring: offsets change per draw).
- **Camera buffer**: 512 bytes, descriptor-table param 29 (compute and graphics) or 28, bound for most passes
  (first in the frame: cse029bbaa). Copies per draw with identical camera data. Layout so far
  (floats, row-vector order as stored):
  - 64..127: camera rotation 3x3 (rows at 64, 80, 96, w = 0), then (0,0,0,1) at 112: view without
    translation (RAGE renders camera-relative).
  - 128..191: jittered projection, reverse Z: (1.171876,0,0,0) (0,2.083334,0,0) (jx, jy, 1.4988e-5, -1)
    (0,0,0.1498793,0). y/x scale = 16/9, vertical FOV ~51.3 deg, near ~0.15. Jitter in clip space:
    byte 160 = -2*jx/W, byte 164 = +2*jy/H (jx, jy = the DLSS jitter in pixels). The jitter in the buffer
    belongs to a DLSS call 2-3 calls after the one current at bind time (frames recorded ahead).
  - The same jitter again at 432/436 (another projection-like block). A 256-byte buffer in param 31 (psb82aa76d)
    shares bytes 64..191.
  - 0..63 and 192..511: to be mapped (0.0.3 dumps whole buffers).
- Shaders are DXBC SM 5.1 (fxc /dumpbin works; dxc doesn't).
- ps1af8e6ca: plain copy (sample T0[90]) into the HUD target.
- **ps8405e2ef** (HUD target -> back buffer): sample T2[91]; optional sRGB-style decode (CB1[18][0].w/z,
  [2].w, [3].xyz); optional 3D LUT T3[111] (CB1[18][4].x, with a log or PQ shaper from CB0[17][8]);
  BT.709 -> BT.2020 (0.627404 0.329282 0.043314 / 0.069097 0.919540 0.011361 / 0.016392 0.088013 0.895595);
  times CB1[18][0].x, divided by CB1[18][3].w (nits scale, 10000 for PQ); PQ encode (m1 0.159302, m2 78.84375,
  c1 0.835938, c2 18.851562, c3 18.6875); optional blue-noise dither (CB0[17][2]). The HUD-less copy needs the
  same encode (same constants) for DLSS-G.

## Probe 0.0.3 run (2026-12-16, camera turning) - camera buffer map

Bound first in the frame for cse029bbaa (compute, table param 29); per-draw copies for every pass. Row-vector
matrices (v * M), as stored:

| bytes | content |
|---|---|
| 0..63 | world of the draw, camera-relative (full-screen passes: identity + camera position at 48) |
| 64..127 | view rotation (camera-relative view: no translation) |
| 128..191 | jittered projection, reverse Z, near changes per frame (0.137..0.140); jitter at 160/164 = (-2jx/W, +2jy/H) |
| 192..255 | inverse view rotation (transpose of 64) |
| **256..271** | **camera world position** (x, y, z, 1) |
| 272..511 | pass-specific. Object draws (ps6643ad43, ps112875a4, ...): previous world 272, previous view rotation 336 with camera delta at 384, previous projection 400, ...; cse029bbaa: another camera block (view 320, projection with the NEXT DLSS jitter at 384, inverse 448) |

Plan for frame generation: read the camera from cse029bbaa's buffer (layout checked: [172] == -1,
[128] > 0, [148] > 0), key it by its jitter, and at each DLSS evaluate take the camera whose jitter matches
the call's. View = translate(-pos) * rotation(64); projection = 128 with 160/164 zeroed (unjittered); previous
frame kept by us -> clipToPrevClip / prevClipToClip, as in CallistoDLSS.

## Open questions for the probe (0.0.1)

1. Do the game's DLSS calls reach `_nvngx.dll`'s exports? (log: `NGX EvaluateFeature`, caller module)
2. DLSS inputs: depth format and whether inverted, motion vector format/scale and low-res/jittered flags,
   exposure, HDR flag, whether the colour input is pre-tonemap (then the UI-free final frame is far later).
3. Swapchain: format and colour space in HDR (Streamline wants rgb10a2 PQ or rgba16f scRGB).
4. Where the HUD starts drawing on the back buffer (F10 capture, after the DLSS EVALUATE line).
5. Which constant buffer carries the camera: the capture searches every root CBV for the frame's jitter.

## 6. 0.1.0 crash at start: ScriptHookRDR2 races the swapchain

0.1.0/0.1.1 crashed while Streamline started inside the game's CreateSwapChainForHwnd. The fault is on
ScriptHookRDR2's init thread (ScriptHookRDR2.dll+0x4840, reading null); RDR2.exe+0x13697d is the game's
crash handler faulting after it. ScriptHook (1.9 Tester) polls `FindWindowA("sgaWindow", "Red Dead
Redemption 2")` with Sleep; once the window exists it scans patterns and dereferences the game's
IDXGISwapChain global (then hooks vtable slot 8, Present). The game creates the window just before the
swapchain; Streamline's start takes about 3 s (CallistoDLSS sl.log: plugins mapped at 1.4 s, ready at 3.3 s),
so the global is still null. 0.1.2 hooked FindWindow* (A/W/ExA/ExW, MinHook) in the add-on, but ReShade unloads the
add-on between the game's startup test devices and the game registered sgaWindow in such a gap, so ScriptHook
still found it. 0.1.3 moves the hooks to RDR2FG-WindowHold.dll (pinned, never unloaded): while frame generation is enabled,
for that class or title from any module but RDR2.exe returns null from add-on load until the first
Present through Streamline (or Streamline fails, or 120 s).

## 7. 0.1.4 crash in the world: NGX initialized on the native device

With frame generation on, Streamline starts NGX (Init_ProjectID from sl.common) with the native D3D12
device before the game's Init_Ext, which passes ReShade's proxy device. The game's first DLSS evaluate in the
world then crashed in ReShade: NGX's DLSS snippet -> dxgi.dll+0x124f15 (ReShade's command list proxy
decoding a GPU descriptor handle: index = handle >> 28 into its heap table, null). NGX's descriptor heaps were
created on the native device, so their GPU handles aren't ReShade's encoded ones. 0.1.5: when NGX was first
initialized with a native device, the game's CreateFeature/EvaluateFeature get the native command list behind
ReShade's proxy (proxy + 8 = command_list_impl, get_native()); ReShade then sees no DLSS commands.

## 8. 0.1.6: first frames tagged, then most presents without inputs

The camera reader works (cse029bbaa binds its tables in more than one call; param 0 b29 holds the camera after
other CBVs). Frame generation turned on 80 ms after the first tagged frame, then paused: Streamline at a Present
could not find depth/motion tags for that frame (inputs given to the previous frame's token). 0.1.7: inputs go
to the frame after the next Present when the next one has its set already (as CallistoDLSS), depth plane 0 and
motion vectors are copied right after the DLSS call into 3 rotating copies (depth plane 0 is DEPTH_READ
there, the stencil plane DEPTH_WRITE, motion vectors shader resources), and the first 120 inputs/presents are
traced in the log, with a summary of why presents lack inputs every 600 presents.

## 9. 0.1.7: inputs and presents in step, then Streamline's handle 1 replaced the game's

The trace showed one set of inputs per Present, in order (the game doesn't submit ahead here). Tagging stopped
right after Streamline created its DLSS-G feature: Streamline's NGX context numbers handles from 1 as the game's
does, so its FrameGeneration feature (handle 1) replaced the game's DLSS SuperSampling entry in our table, and the
game's evaluates (handle 1) no longer counted as DLSS. 0.1.8: only features created/released by RDR2.exe go in it.

## 10. 0.1.8 works (2026-12-17)

Frame generation 2x ran in the open world (DLSS-G state on, 2 frames presented per game frame, status 0); the
user saw no ghosting or smearing. It paused once when the camera pass stopped updating (camera buffers held one
jitter, 261 DLSS calls without a matching camera, about 2 s before the game was closed): the expected pause.

## 11. 0.2.0: HUD-less colour (steady HUD)

ps8405e2ef disassembled: c = T2[91] (the HUD target); unless CB1[18][0].w != 0 and [0].z == 0 (as uints) it is
decoded (c < 0.003131/[2].w ? c/[2].w : pow((c+[3].z)/[3].y, 1/[3].x)); optional 3D LUT T3[111] when [4].x != 0
(shaper from CB0[17][8]); BT.709 -> 2020; times [0].x, divided by [3].w; PQ; optional blue-noise dither
(CB0[17][2]). ps1af8e6ca copies psa8b56269's output into the HUD target before the HUD. 0.2.0 copies the HUD
target at the first bind/draw/dispatch after ps1af8e6ca's draw (still RENDER_TARGET), reads CB1 b18 when
ps8405e2ef's tables are bound, and at the Present runs src/hudless.hlsl (the same encode, no LUT, no dither)
on its own command list on the swapchain's queue into a back-buffer-format texture tagged HUDLessColor.
With the game's LUT on it gives no HUD-less frames (logged).

## 12. SDR output (0.3.3 probe, 0.4.0)

In SDR the swapchain is 3840x2160 format 87 (BGRA8, sRGB colour space). ps1af8e6ca, which in HDR copies the
scene into the r11g11b10f HUD target, draws the finished scene straight into the back buffer in SDR, and the
HUD is drawn on top; ps8405e2ef does not run. So the copy taken after ps1af8e6ca's draw is already the SDR
HUD-less frame: 0.4.0 tags it as it is (no encode pass). Other shaders seen drawing into the SDR back buffer
are menu, loading-screen and HUD passes.

## 13. Vulkan (probes 1-2, vulkan branch, 2026-12-21)

ReShade as a Vulkan layer; the game on Vulkan, SDR (B8G8R8A8_UNORM, sRGB), DLSS Balanced 2227x1253 -> 3840x2160.

- Device: queues family 0 x1, family 2 x8, family 1 x2 (families: 0 graphics x16, 1 transfer x2, 2 compute x8, ...).
  Extensions include VK_KHR_swapchain, VK_EXT_full_screen_exclusive, VK_EXT_hdr_metadata, VK_KHR_push_descriptor,
  VK_KHR_timeline_semaphore, VK_EXT_buffer_device_address; GITC Uplift adds external_semaphore_win32, timeline
  semaphores and buffer device address. The game's vkCreateInstance happens before add-ons load; vkCreateDevice is
  hooked through vulkan-1.dll's export. Device functions are hooked when vkGetDeviceProcAddr hands them out
  (at init_device the loader can't give them yet). ScriptHookRDR2 makes a second, small Vulkan device later.
- DLSS: NGX VULKAN_CreateFeature/EvaluateFeature (through gitc-uplift.addon64 when Uplift is loaded). Inputs as on
  D3D12: colour 2227x1253 R16G16B16A16_SFLOAT, output 3840x2160 same format (storage), depth D32_SFLOAT_S8_UINT
  (aspect depth|stencil), motion R16G16_SFLOAT at render size (MVLowRes, scale 1,1), exposure 1x1 R32_SFLOAT,
  bias mask R8_UNORM. Flags IsHDR MVLowRes DepthInverted.
- Camera: the same 272-byte block (rotation at float 16, projection at 32, jitter at projection [8],[9] in clip
  space, position at 64) in the game's 128 MB persistently mapped uniform ring (one VkBuffer over one
  VkDeviceMemory), bound through descriptor sets (no dynamic offsets) in compute passes before DLSS. Its jitter
  matches the DLSS call's (-2 jx / w, 2 jy / h). At the DLSS call the CPU has already written the next frame's blocks.
- End of frame (SDR): post-processing into a 3840x2160 r11g11b10 target (ps69f6117b), then vs1892a7f5 ps6d475d0b
  draws it into the back buffer, then the HUD and minimap draw on top (vsefb419d1 ps7512512b, vs2d876309
  ps5105ff26). HUD-less frame = the back buffer right after ps6d475d0b, as on D3D12 in SDR.
- Not yet seen: HDR on Vulkan.

## 14. Frame generation on Vulkan (1.1.0)

- Streamline starts (slInit, renderAPI Vulkan) at the first vkGetInstanceProcAddr call from RDR2.exe with an
  instance; at the game's vkCreateDevice the add-on adds what slGetFeatureRequirements lists (DLSS-G: 1 graphics
  + 2 compute queues in family 0 after the game's, 1 optical-flow queue in family 5, VK_NV_optical_flow,
  low_latency2, timeline semaphores, sync2, ...), plus VK_EXT_private_data, then calls slSetVulkanInfo. The
  game makes several instances at start; the one used is the newest RDR2.exe created before its device.
- The game's real instance may predate the add-on, so its device is Vulkan 1.1: Streamline asks for 1.3 core
  names (vkCreatePrivateDataSlot, vkQueueSubmit2, ...) and gets the KHR/EXT function when the core one is null.
- Streamline's vkCreateWin32SurfaceKHR crashes before slSetVulkanInfo (its instance table is empty): the game's
  surfaces are made as usual, and at its swapchain Streamline makes a second surface for the same window and the
  swapchain is made on that one.
- The game acquires with vkAcquireNextImage2KHR, which Streamline doesn't intercept: it goes to Streamline's
  vkAcquireNextImageKHR (the real swapchain has 6 images, the game knows 3).
- On Vulkan the driver also makes a D3D12 device and DXGI swapchain of its own: the D3D12 path ignores them.
- Inputs: right after the game's DLSS call, depth (a depth-only view of its D32S8 image, tagged
  DEPTH_STENCIL_READ_ONLY_OPTIMAL) and motion vectors (SHADER_READ_ONLY_OPTIMAL) are tagged eOnlyValidNow on its
  command buffer; the camera comes from compute descriptor-set binds (set binding 0, a 272-byte block in the
  mapped uniform ring), matched to the DLSS jitter.
- Steady HUD: ps6d475d0b's draw into the back buffer ends a command buffer (the HUD is drawn in another); at the
  game's vkEndCommandBuffer the back buffer is tagged HUDLessColor (eOnlyValidNow, COLOR_ATTACHMENT_OPTIMAL).
- ReShade.ini VulkanCapture=1 turns the frame capture (F10) back on.
