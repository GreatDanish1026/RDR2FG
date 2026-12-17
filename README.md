# RDR2FG

A ReShade add-on that adds NVIDIA DLSS Frame Generation (including Multi Frame Generation) to Red Dead
Redemption 2, on top of the game's own DLSS. Story mode only: don't take it into Red Dead Online.

## What it does

- **DLSS Frame Generation**: 2x, 3x, 4x or Dynamic, through NVIDIA Streamline. It takes depth and motion
  vectors from the game's own DLSS call and the camera from the game's camera buffer.
- **Steady HUD**: also gives frame generation each frame without the HUD, so the minimap, prompts and
  subtitles don't smear or wobble in generated frames. HDR output only for now (off in SDR).
- **NVIDIA Reflex** (needed by frame generation), with an optional **Boost** mode.
- Frame generation pauses by itself in menus, the map and loading screens, where the game stops using DLSS,
  and resumes when you return.

## Requirements

- An NVIDIA RTX 40 or 50 series GPU (3x and 4x need an RTX 50) and a recent driver.
- The game on **DirectX 12** (Graphics > Advanced > Graphics API), with **DLSS** on, and the game's own
  **NVIDIA Reflex set to Off** (frame generation runs Reflex itself).
- HDR or SDR output.
- ReShade 6.x **with full add-on support**, installed for DirectX 12 as `dxgi.dll`.

## Install

Copy these into the game folder (next to `RDR2.exe`):

- `RDR2FG.addon64`
- `RDR2FG-WindowHold.dll` (stops ScriptHookRDR2 and similar mods from crashing while frame generation starts)
- the `streamline` folder (NVIDIA's Streamline runtime and DLSS-G)

Start the game. Press **F1** (or your ReShade overlay key) and open the RDR2FG tab:

| Setting | |
|---|---|
| DLSS Frame Generation | Off, 2x, 3x, 4x, Dynamic. Turning it on from Off takes a game restart; the rest switch right away. Default 2x. |
| NVIDIA Reflex | Reflex, or Reflex + Boost (keeps the GPU clocks up when the CPU limits the frame rate; uses more power). |
| Object separation | How far apart in depth two things must be to be treated as separate objects (default 40). |
| Steady HUD | On by default; works with HDR output only for now. |

The settings are saved in `ReShade.ini` under `[RDR2FG]`.

## Troubleshooting

- The overlay's first lines say whether frame generation is running, and why not when it isn't.
- `RDR2FG.log` next to `RDR2.exe` is the add-on's log; `streamline\sl.log` is Streamline's.
- If the game's colour grading LUT is on, the add-on gives frame generation no HUD-less frames (the log
  says so); frame generation still works, with the HUD as without Steady HUD.

## Building

```
.\build.ps1 -Install
```

Needs Visual Studio 2022+ with the C++ x64 tools. `-Install` copies the add-on, the window-hold DLL and the
Streamline runtime into the game folder (the path is in `build.ps1`). How the game was worked out:
[docs/FINDINGS.md](docs/FINDINGS.md).

## Credits

GreatDanish. Uses NVIDIA Streamline (see `streamline\streamline.license.txt` and `reflex.license.txt`),
ReShade's add-on API, Dear ImGui and MinHook.
