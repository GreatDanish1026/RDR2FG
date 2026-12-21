# RDR2FG

A ReShade add-on that adds NVIDIA DLSS Frame Generation (including Multi Frame Generation) to Red Dead
Redemption 2, on top of the game's own DLSS. Story mode only: don't take it into Red Dead Online.

## What it does

- **DLSS Frame Generation**: 2x, 3x, 4x or Dynamic, through NVIDIA Streamline. It takes depth and motion
  vectors from the game's own DLSS call and the camera from the game's camera buffer.
- **Steady HUD**: also gives frame generation each frame without the HUD, so the minimap, prompts and
  subtitles don't smear or wobble in generated frames. Works in HDR and SDR (DirectX 12) and on Vulkan.
- **NVIDIA Reflex** (needed by frame generation), with an optional **Boost** mode.
- Frame generation pauses by itself in menus, the map and loading screens, where the game stops using DLSS,
  and resumes when you return.
- Works on **DirectX 12 and Vulkan** (the game's Graphics API setting; the add-on follows it).
- Works alongside other ReShade add-ons that wrap the game's DLSS, such as GITC Uplift.

## Requirements

- An NVIDIA RTX 40 or 50 series GPU (3x and 4x need an RTX 50) and a recent driver.
- The game on **DirectX 12 or Vulkan** (Graphics > Advanced > Graphics API), with **DLSS** on, and the
  game's own **NVIDIA Reflex set to Off** (frame generation runs Reflex itself).
- HDR or SDR output (the game offers HDR on DirectX 12 only).
- ReShade 6.x **with full add-on support**, installed for the API the game uses: for DirectX 12 as
  `dxgi.dll` in the game folder, for Vulkan with ReShade's setup choosing Vulkan.

## Install

Copy these into the game folder (next to `RDR2.exe`):

- `RDR2FG.addon64`
- `RDR2FG-WindowHold.dll` (stops ScriptHookRDR2 and similar mods from crashing while frame generation starts)
- the `streamline` folder (NVIDIA's Streamline runtime and DLSS-G)

On its first start the add-on copies the game's `nvngx_dlss.dll` into `streamline` (Streamline needs the
game's DLSS there), and again whenever the game's copy changes.

To uninstall, delete those three and `RDR2FG.log`.

Start the game. Press **F1** (or your ReShade overlay key) and open the RDR2FG tab:

| Setting | |
|---|---|
| DLSS Frame Generation | Off, 2x, 3x, 4x, Dynamic. Turning it on from Off takes a game restart; the rest switch right away. Default 2x. |
| NVIDIA Reflex | Reflex, or Reflex + Boost (keeps the GPU clocks up when the CPU limits the frame rate; uses more power). |
| Object separation | How far apart in depth two things must be to be treated as separate objects (default 40). |
| Steady HUD | On by default. |

The settings are saved in `ReShade.ini` under `[RDR2FG]`.

## Troubleshooting

- The overlay's first lines say whether frame generation is running, and why not when it isn't.
- `RDR2FG.log` next to `RDR2.exe` is the add-on's log; `streamline\sl.log` is Streamline's.
- After switching the game's Graphics API, restart the game, and install ReShade for the new API.
- On Vulkan the add-on makes Streamline part of the game's Vulkan device as it is created; if that fails the
  game still starts, without frame generation, and the log says why.
- In HDR, if the game's colour grading LUT is on, the add-on gives frame generation no HUD-less frames (the log
  says so); frame generation still works, with the HUD as without Steady HUD.

## Building

```
.\build.ps1 -Install
.\build.ps1 -Package
```

Needs Visual Studio 2022+ with the C++ x64 tools, the Windows SDK's `fxc`, the Vulkan headers (in
`third_party\vulkan\include`), and NVIDIA's Streamline 2.14.16
release (its `bin\x64` copied to `third_party\streamline\bin\x64`). `-Package` makes the release zip. `-Install` copies the add-on, the window-hold DLL and the
Streamline runtime into the game folder (the path is in `build.ps1`). How the game was worked out:
[docs/FINDINGS.md](docs/FINDINGS.md).

## Credits

GreatDanish. Uses NVIDIA Streamline (see `streamline\streamline.license.txt` and `reflex.license.txt`),
ReShade's add-on API, Dear ImGui, MinHook and the Khronos Vulkan headers (see `THIRD_PARTY_NOTICES.txt`). MIT licensed (`LICENSE`).
Not affiliated with Rockstar Games or NVIDIA.
